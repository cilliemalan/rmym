#pragma once

#include <string>

#include "core/devices/virtio.hpp"
#include "core/host/file.hpp"

namespace mym {

/// A disk of a machine, as its configuration names it (INT-CFG-005). So far
/// every disk is read-only to the guest; whether it is, whether it may be
/// committed and its write capacity come with the delta.
struct DiskConfig {
    /// The disk file, as UTF-8 on every host.
    std::string path;
};

namespace disk {

inline constexpr u64 sector_size = 512;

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

/// A disk: a virtio block device whose contents are those of a disk file
/// (BEH-DEV-060). The file is raw, and the guest never changes it
/// (ADR-0010). So far a disk is read-only: a write is answered with an I/O
/// error.
class Disk final : public VirtioModel {
public:
    /// Opens the disk file. Throws Error(host_failure) if the host refuses,
    /// and Error(invalid_image) for a file that is empty or not whole
    /// sectors.
    explicit Disk(const DiskConfig& config);

    u32 device_id() const noexcept override { return 2; }
    u64 features() const noexcept override;
    u32 queue_count() const noexcept override { return 1; }
    std::span<const u8> configuration() const noexcept override { return configuration_; }
    virtio::Handled handle(u32 queue, const virtio::Request& request, u32& written) override;

    /// The size of the disk in bytes.
    u64 size() const noexcept { return file_.size(); }

private:
    host::File file_;
    u8 configuration_[disk::configuration_size] = {};
};

} // namespace mym
