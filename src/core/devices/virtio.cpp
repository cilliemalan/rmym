#include "core/devices/virtio.hpp"

#include <bit>

#include "core/devices/plic.hpp"
#include "core/hart.hpp"
#include "core/snapshot.hpp"

namespace mym {

using namespace virtio;

namespace {

// A descriptor: the address of a buffer, its length, flags, and the next
// descriptor of the chain.
constexpr u64 descriptor_size = 16;
// The ring a driver makes buffers available in: flags, an index, and an
// entry for each descriptor. The one a device gives them back in: the same,
// with entries of a descriptor and a length.
constexpr u64 ring_header_size = 4;
constexpr u64 available_entry_size = 2;
constexpr u64 used_entry_size = 8;

} // namespace

void VirtioMmio::connect(Plic& plic, u32 source, std::atomic<bool>& host_failed) noexcept {
    plic_ = &plic;
    plic_source_ = source;
    host_failed_ = &host_failed;
}

u64 VirtioMmio::offered() const noexcept {
    return model_->features() | feature_version_1;
}

/// Puts the level of the interrupt line on the interrupt controller. Called
/// with the mutex held, after anything that can change the level.
void VirtioMmio::drive_interrupt() {
    if (plic_ != nullptr) {
        plic_->set_level(plic_source_, interrupt_status_ != 0);
    }
}

void VirtioMmio::reset_device() noexcept {
    status_ = 0;
    interrupt_status_ = 0;
    device_features_select_ = 0;
    driver_features_select_ = 0;
    driver_features_ = 0;
    queue_select_ = 0;
    for (Queue& queue : queues_) {
        queue = Queue{};
    }
    if (model_ != nullptr) {
        model_->reset();
    }
}

void VirtioMmio::reset() {
    const std::lock_guard lock(mutex_);
    reset_device();
    drive_interrupt();
}

void VirtioMmio::save(SnapshotWriter& out) const {
    const std::lock_guard lock(mutex_);
    out.word(status_);
    out.word(interrupt_status_);
    out.word(device_features_select_);
    out.word(driver_features_select_);
    out.quad(driver_features_);
    out.word(queue_select_);
    for (const Queue& queue : queues_) {
        out.word(queue.size);
        out.flag(queue.ready);
        out.quad(queue.descriptors);
        out.quad(queue.driver);
        out.quad(queue.device);
        out.word(queue.next_available);
        out.word(queue.used);
    }
    model_->save(out);
}

void VirtioMmio::load(SnapshotReader& in) {
    using snapshot::require;
    const std::lock_guard lock(mutex_);
    // Each register holds what a write of it can leave (IMP-SNAP-004).
    status_ = in.word();
    require((status_ & ~(status_acknowledge | status_driver | status_driver_ok |
                         status_features_ok | status_needs_reset | status_failed)) == 0,
            "a virtio device has a status there is none of");
    interrupt_status_ = in.word();
    require((interrupt_status_ & ~(interrupt_used | interrupt_configuration)) == 0,
            "a virtio device raises an interrupt there is none of");
    device_features_select_ = in.word();
    driver_features_select_ = in.word();
    driver_features_ = in.quad();
    require((status_ & status_features_ok) == 0 || ((driver_features_ & ~offered()) == 0 &&
                                                    (driver_features_ & feature_version_1) != 0),
            "a virtio device agreed to features it does not offer");
    queue_select_ = in.word();
    for (u32 index = 0; index < max_queues; ++index) {
        Queue& queue = queues_[index];
        queue.size = in.word();
        queue.ready = in.flag();
        queue.descriptors = in.quad();
        queue.driver = in.quad();
        queue.device = in.quad();
        const u32 next_available = in.word();
        const u32 used = in.word();
        require(next_available <= 0xffff && used <= 0xffff, "a virtio queue's index is too wide");
        queue.next_available = static_cast<u16>(next_available);
        queue.used = static_cast<u16>(used);
        require(!queue.ready || (queue.size <= max_queue_size && std::has_single_bit(queue.size)),
                "a virtio queue is ready with a size it cannot have");
        require(index < model_->queue_count() ||
                    (queue.size == 0 && !queue.ready && queue.descriptors == 0 &&
                     queue.driver == 0 && queue.device == 0 && next_available == 0 && used == 0),
                "a virtio device has a queue it does not have");
    }
    model_->load(in);
    drive_interrupt();
}

/// BEH-DEV-072: the driver did what no driver does. The device says so and
/// does nothing more until it is reset.
void VirtioMmio::needs_reset() {
    status_ |= status_needs_reset;
    if ((status_ & status_driver_ok) != 0) {
        interrupt_status_ |= interrupt_configuration;
        drive_interrupt();
    }
}

u32 VirtioMmio::read_register(u64 offset) const noexcept {
    switch (offset) {
    case reg_magic:
        return magic;
    case reg_version:
        return mmio_version;
    case reg_device_id:
        return model_ != nullptr ? model_->device_id() : 0; // 0: the slot is empty
    case reg_vendor_id:
        return vendor;
    default:
        break;
    }
    if (model_ == nullptr) {
        return 0;
    }
    const Queue* const queue =
        queue_select_ < model_->queue_count() ? &queues_[queue_select_] : nullptr;
    switch (offset) {
    case reg_device_features:
        return device_features_select_ == 0   ? static_cast<u32>(offered())
               : device_features_select_ == 1 ? static_cast<u32>(offered() >> 32)
                                              : 0;
    case reg_queue_size_max:
        return queue != nullptr ? max_queue_size : 0;
    case reg_queue_ready:
        return queue != nullptr && queue->ready ? 1 : 0;
    case reg_interrupt_status:
        return interrupt_status_;
    case reg_status:
        return status_;
    default:
        return 0; // write-only, or not a register; the configuration never changes
    }
}

void VirtioMmio::write_status(u32 value) {
    if (value == 0) {
        reset_device(); // BEH-DEV-073
        drive_interrupt();
        return;
    }
    value &=
        status_acknowledge | status_driver | status_driver_ok | status_features_ok | status_failed;
    if ((value & status_features_ok) != 0 && (status_ & status_features_ok) == 0) {
        // BEH-DEV-071: only what was offered, and version 1 with it.
        const bool acceptable =
            (driver_features_ & ~offered()) == 0 && (driver_features_ & feature_version_1) != 0;
        if (!acceptable) {
            value &= ~status_features_ok;
        }
    }
    status_ = value | (status_ & status_needs_reset);
}

void VirtioMmio::write_register(Hart& hart, u64 offset, u32 value) {
    if (model_ == nullptr) {
        return;
    }
    Queue* const queue = queue_select_ < model_->queue_count() ? &queues_[queue_select_] : nullptr;
    // A queue is described before it is made ready, and not after.
    Queue* const open = queue != nullptr && !queue->ready ? queue : nullptr;
    const auto set_low = [value](u64& address) { address = (address & ~u64{0xffff'ffff}) | value; };
    const auto set_high = [value](u64& address) {
        address = (address & 0xffff'ffff) | u64{value} << 32;
    };
    switch (offset) {
    case reg_device_features_select:
        device_features_select_ = value;
        break;
    case reg_driver_features_select:
        driver_features_select_ = value;
        break;
    case reg_driver_features:
        if ((status_ & status_features_ok) == 0) {
            if (driver_features_select_ == 0) {
                driver_features_ = (driver_features_ & ~u64{0xffff'ffff}) | value;
            } else if (driver_features_select_ == 1) {
                driver_features_ = (driver_features_ & 0xffff'ffff) | u64{value} << 32;
            } else if (value != 0) {
                driver_features_ |= ~offered(); // a feature there is none of: not acceptable
            }
        }
        break;
    case reg_queue_select:
        queue_select_ = value;
        break;
    case reg_queue_size:
        if (open != nullptr) {
            open->size = value;
        }
        break;
    case reg_queue_ready:
        if (queue != nullptr) {
            // A queue of no size, of a size that is no power of two, or of
            // more entries than there may be is not made ready.
            queue->ready = value == 1 && queue->size != 0 && queue->size <= max_queue_size &&
                           std::has_single_bit(queue->size);
        }
        break;
    case reg_queue_notify:
        notify(hart, value);
        break;
    case reg_interrupt_acknowledge:
        interrupt_status_ &= ~value;
        drive_interrupt();
        break;
    case reg_status:
        write_status(value);
        break;
    case reg_queue_descriptors_low:
        if (open != nullptr) {
            set_low(open->descriptors);
        }
        break;
    case reg_queue_descriptors_high:
        if (open != nullptr) {
            set_high(open->descriptors);
        }
        break;
    case reg_queue_driver_low:
        if (open != nullptr) {
            set_low(open->driver);
        }
        break;
    case reg_queue_driver_high:
        if (open != nullptr) {
            set_high(open->driver);
        }
        break;
    case reg_queue_device_low:
        if (open != nullptr) {
            set_low(open->device);
        }
        break;
    case reg_queue_device_high:
        if (open != nullptr) {
            set_high(open->device);
        }
        break;
    default:
        break; // read-only, or not a register
    }
}

bool VirtioMmio::read(Hart& /*hart*/, u64 offset, unsigned size, u64& value) {
    const std::lock_guard lock(mutex_);
    if (offset >= reg_config) {
        // The device's configuration, in bytes: any width will do, and what
        // lies beyond it reads as zero.
        value = 0;
        if (model_ != nullptr) {
            const std::span<const u8> configuration = model_->configuration();
            for (unsigned index = 0; index < size; ++index) {
                const u64 at = offset - reg_config + index;
                if (at < configuration.size()) {
                    value |= u64{configuration[static_cast<std::size_t>(at)]} << (8 * index);
                }
            }
        }
        return true;
    }
    // The registers are 32 bits wide and are read and written whole.
    if (size != 4 || offset % 4 != 0) {
        return false;
    }
    value = read_register(offset);
    return true;
}

bool VirtioMmio::write(Hart& hart, u64 offset, unsigned size, u64 value) {
    const std::lock_guard lock(mutex_);
    if (offset >= reg_config) {
        return true; // nothing in a configuration is the driver's to change
    }
    if (size != 4 || offset % 4 != 0) {
        return false;
    }
    write_register(hart, offset, static_cast<u32>(value));
    return true;
}

/// Follows the chain of descriptors that begins at `head` and lists its
/// buffers in request_. False if it is no chain a driver makes: it leaves
/// the table, is longer than the queue, which a loop is, uses what was not
/// offered, has a buffer to read after one to write, or names memory that
/// is not RAM.
bool VirtioMmio::gather(const Queue& queue, const u8* descriptors, u16 head) {
    request_.readable.clear();
    request_.writable.clear();
    u32 index = head;
    for (u32 count = 0;; ++count) {
        if (index >= queue.size || count == queue.size) {
            return false;
        }
        // Each field is read once: the memory is the guest's, and another
        // hart may change it meanwhile.
        const u8* const descriptor = descriptors + descriptor_size * index;
        const u64 address = load_le<u64>(descriptor);
        const u32 length = load_le<u32>(descriptor + 8);
        const u16 flags = load_le<u16>(descriptor + 12);
        const u16 next = load_le<u16>(descriptor + 14);
        if ((flags & ~(descriptor_next | descriptor_write)) != 0) {
            return false; // indirect descriptors are not offered
        }
        u8* const data = bus_.ram(address, length); // IMP-VIO-002
        if (data == nullptr) {
            return false;
        }
        const Buffer buffer{data, address, length};
        if ((flags & descriptor_write) != 0) {
            request_.writable.push_back(buffer);
        } else if (request_.writable.empty()) {
            request_.readable.push_back(buffer);
        } else {
            return false;
        }
        if ((flags & descriptor_next) == 0) {
            return true;
        }
        index = next;
    }
}

/// The driver says that a queue holds requests. Each is carried out here and
/// now, in the order the driver made them available (BEH-DEV-065).
void VirtioMmio::notify(Hart& hart, u32 index) {
    if (index >= model_->queue_count() || (status_ & status_driver_ok) == 0 ||
        (status_ & status_needs_reset) != 0) {
        return;
    }
    Queue& queue = queues_[index];
    if (!queue.ready) {
        return;
    }
    // The three parts of the queue are where the driver said, and that is
    // checked now, not when it said so (IMP-VIO-002).
    const u8* const descriptors = bus_.ram(queue.descriptors, descriptor_size * queue.size);
    const u8* const available =
        bus_.ram(queue.driver, ring_header_size + available_entry_size * queue.size);
    const u64 used_size = ring_header_size + used_entry_size * queue.size;
    u8* const used = bus_.ram(queue.device, used_size);
    if (descriptors == nullptr || available == nullptr || used == nullptr) {
        needs_reset();
        return;
    }
    // IMP-VIO-003: the device is about to write guest RAM, here and in the
    // buffers of each request. One hold for all of it.
    RamWrite held;
    hart.note_write(held, queue.device, used_size);

    bool answered_any = false;
    for (;;) {
        const u16 driver_index = load_le<u16>(available + 2);
        const u16 waiting = static_cast<u16>(driver_index - queue.next_available);
        if (waiting == 0) {
            break;
        }
        if (waiting > queue.size) {
            needs_reset(); // more than the queue holds
            break;
        }
        const u16 head = load_le<u16>(available + ring_header_size +
                                      available_entry_size * (queue.next_available % queue.size));
        if (!gather(queue, descriptors, head)) {
            needs_reset();
            break;
        }
        for (const Buffer& buffer : request_.writable) {
            hart.note_write(held, buffer.address, buffer.size);
        }
        u32 written = 0;
        const Handled handled = model_->handle(index, request_, written);
        if (handled == Handled::broken) {
            needs_reset();
            break;
        }
        if (handled == Handled::host_failed) {
            // BEH-DEV-067: the request stays where it is, unanswered, and
            // the machine ends the slice.
            host_failed_->store(true, std::memory_order_release);
            hart.end_burst();
            break;
        }
        u8* const entry = used + ring_header_size + used_entry_size * (queue.used % queue.size);
        store_le<u32>(entry, head);
        store_le<u32>(entry + 4, written);
        ++queue.used;
        ++queue.next_available;
        store_le<u16>(used + 2, queue.used);
        answered_any = true;
    }
    if (answered_any && (load_le<u16>(available) & available_no_interrupt) == 0) {
        interrupt_status_ |= interrupt_used;
        drive_interrupt();
    }
}

} // namespace mym
