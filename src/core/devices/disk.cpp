#include "core/devices/disk.hpp"

#include <algorithm>
#include <cstring>

#include "core/error.hpp"
#include "core/snapshot.hpp"

namespace mym {

using namespace disk;

void Disk::validate(const DiskConfig& config) {
    if (config.read_only && config.commit) {
        throw Error(ErrorCode::invalid_argument, "a read-only disk has nothing to commit");
    }
    if (!config.read_only && config.write_capacity % block_size != 0) {
        throw Error(ErrorCode::invalid_argument, "a write capacity is not whole blocks");
    }
}

Disk::Disk(const DiskConfig& config) : config_(config), file_(config.path, config.commit) {
    validate(config);
    if (file_.size() == 0 || file_.size() % sector_size != 0) {
        throw Error(ErrorCode::invalid_image, "a disk file is empty or not whole sectors");
    }
    store_le<u64>(configuration_, file_.size() / sector_size);
    store_le<u32>(configuration_ + 8, max_segment_size);
    store_le<u32>(configuration_ + 12, max_segments);
    store_le<u32>(configuration_ + 20, static_cast<u32>(sector_size));
}

u64 Disk::features() const noexcept {
    return feature_size_max | feature_seg_max | feature_block_size | feature_flush |
           (config_.read_only ? feature_read_only : 0);
}

/// Whether `length` bytes from a sector on are a request the disk takes:
/// whole sectors, no more than a request may carry, and inside the disk.
bool Disk::in_disk(u64 sector, u64 length) const noexcept {
    const u64 sectors = file_.size() / sector_size;
    return length % sector_size == 0 && length <= max_request_size && sector <= sectors &&
           length / sector_size <= sectors - sector;
}

/// Reads what the disk holds: each block from the delta if it is there, and
/// from the file if not. False if the host fails.
bool Disk::read(u64 offset, u8* out, std::size_t count) const noexcept {
    while (count != 0) {
        const u64 number = offset / block_size;
        const std::size_t within = static_cast<std::size_t>(offset % block_size);
        const auto found = delta_.lower_bound(number);
        std::size_t take = 0;
        if (found != delta_.end() && found->first == number) {
            take = std::min<std::size_t>(count, block_size - within);
            std::memcpy(out, found->second->data() + within, take);
        } else {
            // From the file, as far as the next block the delta holds.
            const u64 until = found != delta_.end() ? found->first * block_size : ~u64{0};
            take = static_cast<std::size_t>(std::min<u64>(count, until - offset));
            if (!file_.read_at(offset, out, take)) {
                return false;
            }
        }
        out += take;
        offset += take;
        count -= take;
    }
    return true;
}

/// A block as the file holds it, with zeroes for what lies past the end of
/// a disk that is not whole blocks. Null if the host fails.
std::unique_ptr<Disk::Block> Disk::block_of_file(u64 number) const {
    auto block = std::make_unique<Block>();
    const u64 offset = number * block_size;
    const std::size_t count = static_cast<std::size_t>(std::min(block_size, file_.size() - offset));
    if (!file_.read_at(offset, block->data(), count)) {
        return nullptr;
    }
    return block;
}

/// BEH-DEV-061, BEH-DEV-064: what the guest writes goes to the delta, a
/// block at a time, and the delta grows no further than the capacity. A
/// write either happens whole or changes nothing.
virtio::Handled Disk::write(u64 offset, const virtio::Request& request, u64 length, u8& status) {
    if (length == 0) {
        status = status_ok;
        return virtio::Handled::answered;
    }
    const u64 first = offset / block_size;
    const u64 last = (offset + length - 1) / block_size;
    u64 added = 0;
    for (u64 number = first; number <= last; ++number) {
        added += delta_.contains(number) ? 0u : 1u;
    }
    if (added > capacity_blocks() || delta_.size() > capacity_blocks() - added) {
        status = status_io_error;
        return virtio::Handled::answered;
    }
    // A block that is new to the delta and written only in part keeps the
    // rest of what the file holds there. That is the first and the last at
    // most, and they are read before anything is changed.
    std::unique_ptr<Block> first_block;
    std::unique_ptr<Block> last_block;
    const bool first_partial = offset % block_size != 0 || length < block_size;
    const bool last_partial = (offset + length) % block_size != 0;
    if (first_partial && !delta_.contains(first)) {
        first_block = block_of_file(first);
        if (first_block == nullptr) {
            return virtio::Handled::host_failed;
        }
    }
    if (last != first && last_partial && !delta_.contains(last)) {
        last_block = block_of_file(last);
        if (last_block == nullptr) {
            return virtio::Handled::host_failed;
        }
    }

    // What is written is everything the driver gave to be read after the
    // header, however it divided it among buffers.
    scratch_.resize(static_cast<std::size_t>(length));
    std::size_t skip = header_size;
    std::size_t have = 0;
    for (const virtio::Buffer& buffer : request.readable) {
        const std::size_t skipped = std::min<std::size_t>(skip, buffer.size);
        skip -= skipped;
        std::memcpy(scratch_.data() + have, buffer.data + skipped, buffer.size - skipped);
        have += buffer.size - skipped;
    }

    const u8* from = scratch_.data();
    u64 at = offset;
    u64 left = length;
    for (u64 number = first; number <= last; ++number) {
        std::unique_ptr<Block>& block = delta_[number];
        if (block == nullptr) {
            block = number == first && first_block ? std::move(first_block)
                    : number == last && last_block ? std::move(last_block)
                                                   : std::make_unique<Block>();
        }
        const std::size_t within = static_cast<std::size_t>(at % block_size);
        const std::size_t take = static_cast<std::size_t>(std::min<u64>(left, block_size - within));
        std::memcpy(block->data() + within, from, take);
        from += take;
        at += take;
        left -= take;
    }
    status = status_ok;
    return virtio::Handled::answered;
}

virtio::Handled Disk::handle(u32 /*queue*/, const virtio::Request& request, u32& written) {
    // The header is the first bytes the driver gave to be read, however it
    // divided them among buffers, and the status is the last byte it gave
    // to be written. A request without either is not one.
    u8 header[header_size];
    std::size_t have = 0;
    u64 readable = 0;
    for (const virtio::Buffer& buffer : request.readable) {
        const std::size_t take = std::min<std::size_t>(buffer.size, header_size - have);
        std::memcpy(header + have, buffer.data, take);
        have += take;
        readable += buffer.size;
    }
    u64 writable = 0;
    u8* status = nullptr;
    for (const virtio::Buffer& buffer : request.writable) {
        writable += buffer.size;
        if (buffer.size != 0) {
            status = buffer.data + (buffer.size - 1);
        }
    }
    if (have < header_size || status == nullptr) {
        return virtio::Handled::broken;
    }
    const u32 type = load_le<u32>(header);
    const u64 sector = load_le<u64>(header + 8);
    written = 1;

    switch (type) {
    case request_read: {
        // What is to be read is everything writable but the status.
        const u64 length = writable - 1;
        if (!in_disk(sector, length)) {
            *status = status_io_error; // BEH-DEV-063
            return virtio::Handled::answered;
        }
        u64 offset = sector * sector_size;
        u64 left = length;
        for (const virtio::Buffer& buffer : request.writable) {
            const std::size_t count = static_cast<std::size_t>(std::min<u64>(buffer.size, left));
            if (count != 0 && !read(offset, buffer.data, count)) {
                return virtio::Handled::host_failed; // BEH-DEV-067
            }
            offset += count;
            left -= count;
        }
        *status = status_ok;
        written = static_cast<u32>(length) + 1;
        return virtio::Handled::answered;
    }
    case request_write: {
        const u64 length = readable - header_size;
        if (config_.read_only || !in_disk(sector, length)) {
            *status = status_io_error; // BEH-DEV-063
            return virtio::Handled::answered;
        }
        return write(sector * sector_size, request, length, *status);
    }
    case request_flush:
        *status = status_ok; // nothing the guest does reaches the host's storage
        return virtio::Handled::answered;
    default:
        *status = status_unsupported; // BEH-DEV-062
        return virtio::Handled::answered;
    }
}

void Disk::commit() {
    if (!config_.commit) {
        throw Error(ErrorCode::invalid_state, "the disk is not one that is committed");
    }
    if (delta_.empty()) {
        return;
    }
    // IMP-DISK-003: in rising order, then made durable, and only then is the
    // delta let go. The file is no longer the one its digest was taken of.
    file_digest_.reset();
    for (const auto& [number, block] : delta_) {
        const u64 offset = number * block_size;
        const std::size_t count =
            static_cast<std::size_t>(std::min(block_size, file_.size() - offset));
        if (!file_.write_at(offset, block->data(), count)) {
            throw Error(ErrorCode::host_failure, "a disk file could not be written");
        }
    }
    if (!file_.sync()) {
        throw Error(ErrorCode::host_failure, "a disk file could not be made durable");
    }
    delta_.clear();
}

void Disk::add_delta_to(Digest& digest) const noexcept {
    for (const auto& [number, block] : delta_) {
        digest.add(number);
        digest.add(block->data(), block->size());
    }
}

const Sha256::Value& Disk::file_digest() {
    if (!file_digest_) {
        Sha256 hash;
        std::vector<u8> buffer(std::size_t{1} << 20);
        for (u64 offset = 0; offset < file_.size();) {
            const std::size_t count =
                static_cast<std::size_t>(std::min<u64>(buffer.size(), file_.size() - offset));
            if (!file_.read_at(offset, buffer.data(), count)) {
                throw Error(ErrorCode::host_failure, "a disk file could not be read");
            }
            hash.add(buffer.data(), count);
            offset += count;
        }
        file_digest_ = hash.finish();
    }
    return *file_digest_;
}

// IMP-DISK-004. The digest is one taken already: Machine::snapshot asks for
// it first, so that a file that cannot be read fails the snapshot before
// anything is written.
void Disk::save(SnapshotWriter& out) const {
    if (!file_digest_) {
        throw Error(ErrorCode::invalid_state, "a disk file's digest was not taken");
    }
    out.quad(file_.size());
    out.bytes(*file_digest_);
    out.quad(delta_.size());
    for (const auto& [number, block] : delta_) {
        out.quad(number);
        out.bytes(*block);
    }
}

void Disk::load(SnapshotReader& in) {
    // INT-SNAP-006: the file must be the one the snapshot was taken with.
    // That it is not is no fault of the snapshot's.
    const u64 size = in.quad();
    const std::span<const u8> digest = in.bytes(std::tuple_size<Sha256::Value>::value);
    if (size != file_.size()) {
        throw Error(ErrorCode::disk_mismatch, "a disk file is not of the size the snapshot states");
    }
    const Sha256::Value& mine = file_digest();
    if (!std::equal(digest.begin(), digest.end(), mine.begin())) {
        throw Error(ErrorCode::disk_mismatch,
                    "a disk file is not the one the snapshot was taken with");
    }
    const u64 count = in.quad();
    snapshot::require(count <= capacity_blocks(), "a delta holds more than its disk's capacity");
    const u64 blocks = (file_.size() + block_size - 1) / block_size;
    for (u64 index = 0; index < count; ++index) {
        const u64 number = in.quad();
        snapshot::require(number < blocks && (delta_.empty() || number > delta_.rbegin()->first),
                          "a block of a delta is outside its disk, or out of order");
        const std::span<const u8> bytes = in.bytes(block_size);
        // Past the end of a disk that is not whole blocks there is nothing.
        const std::size_t inside =
            static_cast<std::size_t>(std::min(block_size, file_.size() - number * block_size));
        snapshot::require(std::all_of(bytes.begin() + static_cast<std::ptrdiff_t>(inside),
                                      bytes.end(), [](u8 byte) { return byte == 0; }),
                          "a delta holds bytes past the end of its disk");
        auto block = std::make_unique<Block>();
        std::copy(bytes.begin(), bytes.end(), block->begin());
        delta_.emplace_hint(delta_.end(), number, std::move(block));
    }
}

} // namespace mym
