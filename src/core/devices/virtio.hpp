#pragma once

#include <atomic>
#include <mutex>
#include <span>
#include <vector>

#include "core/bus.hpp"

namespace mym {

class Plic;

namespace virtio {

/// Memory of the guest that a driver put in a queue, checked to be RAM.
struct Buffer {
    u8* data = nullptr;
    /// Where in guest physical memory it is.
    u64 address = 0;
    u32 size = 0;
};

/// One request of a driver: the buffers of a descriptor chain, those the
/// device is to read and then those it is to write, each in the driver's
/// order. A driver may divide either among buffers as it likes, so a device
/// takes each as one run of bytes.
struct Request {
    std::vector<Buffer> readable;
    std::vector<Buffer> writable;
};

/// What became of a request.
enum class Handled {
    /// It is answered, and goes back to the driver.
    answered,
    /// It is not a request of this device: the device needs a reset
    /// (BEH-DEV-072).
    broken,
    /// The host failed the device. The request stays unanswered and the
    /// slice ends (BEH-DEV-067).
    host_failed,
};

/// The feature every device offers and every driver must accept: the
/// interface of version 1 of the specification and later (BEH-DEV-071).
inline constexpr u64 feature_version_1 = u64{1} << 32;

inline constexpr u32 magic = 0x7472'6976; // "virt"
inline constexpr u32 mmio_version = 2;
/// "mym". No registered vendor's.
inline constexpr u32 vendor = 0x006d'796d;

/// The most entries a queue may have (BEH-DEV-071).
inline constexpr u32 max_queue_size = 256;
/// The most queues a device may have.
inline constexpr u32 max_queues = 2;

// The registers of the transport, by their offsets. A device's own
// configuration follows them.
inline constexpr u64 reg_magic = 0x000;
inline constexpr u64 reg_version = 0x004;
inline constexpr u64 reg_device_id = 0x008;
inline constexpr u64 reg_vendor_id = 0x00c;
inline constexpr u64 reg_device_features = 0x010;
inline constexpr u64 reg_device_features_select = 0x014;
inline constexpr u64 reg_driver_features = 0x020;
inline constexpr u64 reg_driver_features_select = 0x024;
inline constexpr u64 reg_queue_select = 0x030;
inline constexpr u64 reg_queue_size_max = 0x034;
inline constexpr u64 reg_queue_size = 0x038;
inline constexpr u64 reg_queue_ready = 0x044;
inline constexpr u64 reg_queue_notify = 0x050;
inline constexpr u64 reg_interrupt_status = 0x060;
inline constexpr u64 reg_interrupt_acknowledge = 0x064;
inline constexpr u64 reg_status = 0x070;
inline constexpr u64 reg_queue_descriptors_low = 0x080;
inline constexpr u64 reg_queue_descriptors_high = 0x084;
inline constexpr u64 reg_queue_driver_low = 0x090;
inline constexpr u64 reg_queue_driver_high = 0x094;
inline constexpr u64 reg_queue_device_low = 0x0a0;
inline constexpr u64 reg_queue_device_high = 0x0a4;
inline constexpr u64 reg_config_generation = 0x0fc;
inline constexpr u64 reg_config = 0x100;

// Bits of the status register.
inline constexpr u32 status_acknowledge = 1;
inline constexpr u32 status_driver = 2;
inline constexpr u32 status_driver_ok = 4;
inline constexpr u32 status_features_ok = 8;
inline constexpr u32 status_needs_reset = 64;
inline constexpr u32 status_failed = 128;

// Bits of the interrupt status register.
inline constexpr u32 interrupt_used = 1;
inline constexpr u32 interrupt_configuration = 2;

// Flags of a descriptor, and of the ring a driver makes buffers available in.
inline constexpr u16 descriptor_next = 1;
inline constexpr u16 descriptor_write = 2;
inline constexpr u16 available_no_interrupt = 1;

} // namespace virtio

/// What a virtio device is, apart from how a driver reaches it: the transport
/// asks it what it offers and hands it requests (IMP-VIO-001). It never reads
/// a queue or follows a guest address itself. It is called with the
/// transport's lock held, by one hart at a time.
class VirtioModel {
public:
    VirtioModel() = default;
    virtual ~VirtioModel() = default;

    VirtioModel(const VirtioModel&) = delete;
    VirtioModel& operator=(const VirtioModel&) = delete;
    VirtioModel(VirtioModel&&) = delete;
    VirtioModel& operator=(VirtioModel&&) = delete;

    /// The device ID of the virtio specification: 2 is a block device.
    virtual u32 device_id() const noexcept = 0;
    /// The features it implements, other than virtio::feature_version_1.
    virtual u64 features() const noexcept = 0;
    /// At most virtio::max_queues.
    virtual u32 queue_count() const noexcept = 0;
    /// Its configuration space, which the driver reads and cannot write.
    virtual std::span<const u8> configuration() const noexcept = 0;

    /// Carries out a request from a queue. The buffers are RAM, and what is
    /// written to the writable ones needs no announcing: the transport has
    /// done that (IMP-VIO-003). `written` is how many bytes were.
    virtual virtio::Handled handle(u32 queue, const virtio::Request& request, u32& written) = 0;

    /// The driver, or the machine, reset the device.
    virtual void reset() noexcept {}

    /// Writes what the device holds, after the transport's own state in the
    /// slot's section of a snapshot, and reads it back (IMP-SNAP-003). What
    /// load reads is untrusted, as a device's is.
    virtual void save(SnapshotWriter& /*out*/) const {}
    virtual void load(SnapshotReader& /*in*/) {}
};

/// One of the machine's virtio-mmio slots (BEH-DEV-070): the registers, the
/// negotiation, the queues and the walking of descriptor chains, for
/// whatever device is in it. With none it reads as an empty slot.
///
/// Everything a driver puts in a queue is the guest's to choose. Every
/// address is checked against the memory map each time it is used, and a
/// chain is followed for no more descriptors than the queue has
/// (IMP-VIO-002); what cannot be a driver's doing leaves the device needing
/// a reset (BEH-DEV-072).
///
/// A request is carried out while the driver notifies the queue
/// (BEH-DEV-065, ADR-0011), by whichever hart does, under the slot's lock
/// (IMP-VIO-004).
class VirtioMmio final : public Device {
public:
    explicit VirtioMmio(Bus& bus) noexcept : bus_(bus) {}

    /// Puts a device in the slot. It must outlive the slot.
    void attach(VirtioModel& model) noexcept { model_ = &model; }

    /// Connects the interrupt line to a source of the interrupt controller,
    /// and says where to record that the host failed a device. Both must
    /// outlive the slot.
    void connect(Plic& plic, u32 source, std::atomic<bool>& host_failed) noexcept;

    bool read(Hart& hart, u64 offset, unsigned size, u64& value) override;
    bool write(Hart& hart, u64 offset, unsigned size, u64 value) override;
    void reset() override;
    /// The transport's state, and then the device's. Only a slot that holds
    /// a device has a section.
    void save(SnapshotWriter& out) const override;
    void load(SnapshotReader& in) override;

    /// Whether a device is in the slot.
    bool occupied() const noexcept { return model_ != nullptr; }

private:
    struct Queue {
        u32 size = 0;
        bool ready = false;
        u64 descriptors = 0;
        u64 driver = 0;
        u64 device = 0;
        /// How far the device has come in what the driver made available,
        /// and in what it has given back.
        u16 next_available = 0;
        u16 used = 0;
    };

    u64 offered() const noexcept;
    u32 read_register(u64 offset) const noexcept;
    void write_register(Hart& hart, u64 offset, u32 value);
    void write_status(u32 value);
    void reset_device() noexcept;
    void needs_reset();
    void drive_interrupt();
    void notify(Hart& hart, u32 index);
    bool gather(const Queue& queue, const u8* descriptors, u16 head);

    Bus& bus_;
    VirtioModel* model_ = nullptr;
    Plic* plic_ = nullptr;
    u32 plic_source_ = 0;
    std::atomic<bool>* host_failed_ = nullptr;

    mutable std::mutex mutex_;
    u32 status_ = 0;
    u32 interrupt_status_ = 0;
    u32 device_features_select_ = 0;
    u32 driver_features_select_ = 0;
    u64 driver_features_ = 0;
    u32 queue_select_ = 0;
    Queue queues_[virtio::max_queues];
    /// The request being carried out, kept so that its lists are not made
    /// anew for each.
    virtio::Request request_;
};

} // namespace mym
