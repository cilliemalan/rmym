#include "core/devices/disk.hpp"

#include <algorithm>
#include <cstring>

#include "core/error.hpp"

namespace mym {

using namespace disk;

Disk::Disk(const DiskConfig& config) : file_(config.path) {
    if (file_.size() == 0 || file_.size() % sector_size != 0) {
        throw Error(ErrorCode::invalid_image, "a disk file is empty or not whole sectors");
    }
    store_le<u64>(configuration_, file_.size() / sector_size);
    store_le<u32>(configuration_ + 8, max_segment_size);
    store_le<u32>(configuration_ + 12, max_segments);
    store_le<u32>(configuration_ + 20, static_cast<u32>(sector_size));
}

u64 Disk::features() const noexcept {
    return feature_size_max | feature_seg_max | feature_read_only | feature_block_size |
           feature_flush;
}

virtio::Handled Disk::handle(u32 /*queue*/, const virtio::Request& request, u32& written) {
    // The header is the first bytes the driver gave to be read, however it
    // divided them among buffers, and the status is the last byte it gave
    // to be written. A request without either is not one.
    u8 header[header_size];
    std::size_t have = 0;
    for (const virtio::Buffer& buffer : request.readable) {
        const std::size_t take = std::min<std::size_t>(buffer.size, header_size - have);
        std::memcpy(header + have, buffer.data, take);
        have += take;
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
        const u64 sectors = file_.size() / sector_size;
        if (length % sector_size != 0 || length > max_request_size || sector > sectors ||
            length / sector_size > sectors - sector) {
            *status = status_io_error; // BEH-DEV-063
            return virtio::Handled::answered;
        }
        u64 offset = sector * sector_size;
        u64 left = length;
        for (const virtio::Buffer& buffer : request.writable) {
            const std::size_t count = static_cast<std::size_t>(std::min<u64>(buffer.size, left));
            if (count != 0 && !file_.read_at(offset, buffer.data, count)) {
                return virtio::Handled::host_failed; // BEH-DEV-067
            }
            offset += count;
            left -= count;
        }
        *status = status_ok;
        written = static_cast<u32>(length) + 1;
        return virtio::Handled::answered;
    }
    case request_write:
        *status = status_io_error; // the disk is read-only (BEH-DEV-063)
        return virtio::Handled::answered;
    case request_flush:
        *status = status_ok; // nothing the guest does reaches the host's storage
        return virtio::Handled::answered;
    default:
        *status = status_unsupported; // BEH-DEV-062
        return virtio::Handled::answered;
    }
}

} // namespace mym
