#pragma once

#include <cstddef>
#include <vector>

#include "core/bits.hpp"
#include "core/digest.hpp"
#include "core/host/memory.hpp"
#include "core/platform.hpp"

namespace mym {

class Hart;

/// A memory-mapped device model. Offsets are relative to the device's base
/// address. `size` is 1, 2, 4 or 8 and the access lies wholly inside the
/// device. A false return raises an access fault in the guest.
///
/// Devices are reached only through the slow path of a memory access
/// (IMP-MEM-005).
class Device {
public:
    Device() = default;
    virtual ~Device() = default;

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Device(Device&&) = delete;
    Device& operator=(Device&&) = delete;

    virtual bool read(Hart& hart, u64 offset, unsigned size, u64& value) = 0;
    virtual bool write(Hart& hart, u64 offset, unsigned size, u64 value) = 0;

    /// Returns the device to its state at machine reset.
    virtual void reset() = 0;
};

/// Guest physical address space: RAM and the devices around it. Every access
/// is checked against the memory map here, so no guest-chosen address is ever
/// used as a host address unchecked (IMP-MEM-003).
class Bus {
public:
    /// Reserves `ram_size` bytes of guest RAM at the platform's RAM base.
    explicit Bus(u64 ram_size);

    /// Maps a device. Ranges must not overlap each other or RAM. The device
    /// must outlive the bus.
    void map(u64 base, u64 size, Device& device);

    u64 ram_size() const noexcept { return ram_size_; }

    /// Whether [address, address + length) lies wholly inside RAM.
    bool in_ram(u64 address, u64 length) const noexcept;

    /// A host pointer to `length` bytes of RAM at `address`, ready for use,
    /// or nullptr if any part of the range is outside RAM.
    u8* ram(u64 address, u64 length);

    /// The guest physical address of a byte of RAM that ram() returned.
    u64 address_of(const u8* memory) const noexcept {
        return platform::ram_base + static_cast<u64>(memory - ram_.data());
    }

    /// Reads `size` bytes (1, 2, 4 or 8) on behalf of `hart`, zero-extended.
    /// Returns false if the access faults.
    bool read(Hart& hart, u64 address, unsigned size, u64& value);

    /// Writes the low `size` bytes (1, 2, 4 or 8) of `value` on behalf of
    /// `hart`. Returns false if the access faults.
    bool write(Hart& hart, u64 address, unsigned size, u64 value);

    /// Adds the contents of RAM to a digest. A page of zeroes adds nothing,
    /// so RAM that was never used and RAM that was zeroed are the same.
    void add_ram_to(Digest& digest) const noexcept;

    /// Returns RAM to zeroes and every device to its reset state.
    void reset();

private:
    struct Mapping {
        u64 base;
        u64 size;
        Device* device;
    };

    const Mapping* find(u64 address, u64 length) const noexcept;

    host::Memory ram_;
    u64 ram_size_;
    std::vector<Mapping> mappings_;
};

} // namespace mym
