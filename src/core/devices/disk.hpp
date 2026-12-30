#pragma once

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/devices/virtio.hpp"
#include "core/digest.hpp"
#include "core/host/file.hpp"
#include "common/sha256.hpp"

namespace mym {

namespace disk {

inline constexpr u64 sector_size = 512;
/// What a delta is kept in, and a write capacity counted in (BEH-DEV-064).
inline constexpr u64 block_size = 4096;
inline constexpr u64 default_write_capacity = u64{1} << 30;

/// The most data one request may carry: the most buffers the device says a
/// request may have, each of the most bytes it says one may have. A request
/// for more is refused (BEH-DEV-063), so that what one notification can cost
/// the host is bounded whatever the guest asks (BEH-SEC-002).
inline constexpr u32 max_segment_size = 64 * 1024;
inline constexpr u32 max_segments = virtio::max_queue_size - 2;
inline constexpr u64 max_request_size = u64{max_segment_size} * max_segments;

// The features of the virtio block device that a disk has (BEH-DEV-062).
inline constexpr u64 feature_size_max = u64{1} << 1;
inline constexpr u64 feature_seg_max = u64{1} << 2;
inline constexpr u64 feature_read_only = u64{1} << 5;
inline constexpr u64 feature_block_size = u64{1} << 6;
inline constexpr u64 feature_flush = u64{1} << 9;

// The types of request, and the status a request is answered with.
inline constexpr u32 request_read = 0;
inline constexpr u32 request_write = 1;
inline constexpr u32 request_flush = 4;
inline constexpr u8 status_ok = 0;
inline constexpr u8 status_io_error = 1;
inline constexpr u8 status_unsupported = 2;

/// What a request begins with: its type, a reserved word, and the sector.
inline constexpr std::size_t header_size = 16;
/// The configuration space: the capacity in sectors, the most bytes in a
/// segment, the most segments, a geometry that is not used, and the size
/// of a block.
inline constexpr std::size_t configuration_size = 24;

} // namespace disk

/// A disk of a machine, as its configuration names it (INT-CFG-005).
struct DiskConfig {
    /// The disk file, as UTF-8 on every host.
    std::string path;
    /// Whether the guest may only read it. Such a disk has no delta.
    bool read_only = false;
    /// Whether it may be committed, for which its file is opened for
    /// writing as well.
    bool commit = false;
    /// How much the guest may write before a commit, in bytes: whole
    /// blocks. Not looked at for a read-only disk.
    u64 write_capacity = disk::default_write_capacity;
};

/// A disk: a virtio block device whose contents are those of a disk file
/// with what the guest has written since in place of them (BEH-DEV-060).
/// The file is raw, and the guest never changes it: its writes go to the
/// disk delta, which is held here, a block at a time, until a commit writes
/// it into the file (BEH-DEV-061, ADR-0010).
///
/// handle() is called by a hart, under the lock of the disk's slot.
/// Everything else is called between slices.
class Disk final : public VirtioModel {
public:
    /// Throws Error(invalid_argument) for a configuration no disk can have.
    static void validate(const DiskConfig& config);

    /// Opens the disk file. Throws Error(host_failure) if the host refuses,
    /// and Error(invalid_image) for a file that is empty or not whole
    /// sectors.
    explicit Disk(const DiskConfig& config);

    u32 device_id() const noexcept override { return 2; }
    u64 features() const noexcept override;
    u32 queue_count() const noexcept override { return 1; }
    std::span<const u8> configuration() const noexcept override { return configuration_; }
    virtio::Handled handle(u32 queue, const virtio::Request& request, u32& written) override;
    void save(SnapshotWriter& out) const override;
    void load(SnapshotReader& in) override;

    /// The size of the disk in bytes.
    u64 size() const noexcept { return file_.size(); }
    const DiskConfig& config() const noexcept { return config_; }
    /// How many blocks the delta holds.
    std::size_t delta_blocks() const noexcept { return delta_.size(); }

    /// Writes the delta into the disk file, has the host make it durable,
    /// and empties the delta (BEH-DEV-066). Throws Error(invalid_state) for
    /// a disk that was not configured to be committed, and
    /// Error(host_failure), with the delta whole, if the host fails.
    void commit();

    /// Adds the delta to a digest, as block numbers and contents in rising
    /// order (IMP-DISK-005). An empty delta adds nothing.
    void add_delta_to(Digest& digest) const noexcept;

    /// The SHA-256 digest of the disk file, which is read whole the first
    /// time this is asked, and again after a commit (INT-SNAP-007). Throws
    /// Error(host_failure) if the file cannot be read.
    const Sha256::Value& file_digest();

private:
    using Block = std::array<u8, disk::block_size>;

    u64 capacity_blocks() const noexcept {
        return config_.read_only ? 0 : config_.write_capacity / disk::block_size;
    }
    bool in_disk(u64 sector, u64 length) const noexcept;
    bool read(u64 offset, u8* out, std::size_t count) const noexcept;
    std::unique_ptr<Block> block_of_file(u64 number) const;
    virtio::Handled write(u64 offset, const virtio::Request& request, u64 length, u8& status);

    DiskConfig config_;
    host::File file_;
    u8 configuration_[disk::configuration_size] = {};
    /// The delta: the blocks the guest has written, by number.
    std::map<u64, std::unique_ptr<Block>> delta_;
    /// What a write carries, gathered from its buffers.
    std::vector<u8> scratch_;
    std::optional<Sha256::Value> file_digest_;
};

} // namespace mym
