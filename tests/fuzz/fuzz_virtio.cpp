// Fuzzes a virtio queue as a hostile driver would leave it (VER-FUZZ-001,
// BEH-DEV-072): the input is what a driver does to a disk's slot, register
// writes and stores to the memory its queue is in, after an honest driver
// has brought the device up. Whatever it does, the machine neither crashes
// nor reads outside its RAM (BEH-SEC-001, BEH-SEC-002).
//
// The input is a sequence of commands:
//   0, register / 4 (a byte), value (four bytes)     a write of a register
//   1, offset (two bytes), count (a byte), bytes     a store to the 64 KiB of
//                                                    RAM the queue is in
#include "../temp_file.hpp"

#include "core/devices/disk.hpp"
#include "core/devices/virtio.hpp"
#include "core/error.hpp"
#include "core/machine.hpp"
#include "core/platform.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace {

using namespace mym::virtio;
using mym::u32;
using mym::u64;
using mym::u8;

constexpr u64 slot = mym::platform::virtio_base;
/// Where the queue and its buffers are, and how much of RAM a command can
/// store to.
constexpr u64 region = mym::platform::ram_base + 0x2'0000;
constexpr std::size_t region_size = 0x1'0000;

/// A disk file of sixteen sectors, there for as long as the fuzzer runs.
const mymtest::TempFile& disk_file() {
    static const mymtest::TempFile file([] {
        std::vector<u8> bytes(16 * 512);
        for (std::size_t index = 0; index < bytes.size(); ++index) {
            bytes[index] = static_cast<u8>(index * 7);
        }
        return bytes;
    }());
    return file;
}

void set(mym::Machine& machine, u64 offset, u32 value) {
    machine.bus().write(machine.hart(0), slot + offset, 4, value);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    mym::MachineConfig config;
    config.ram_mib = 1;
    config.tier_policy = mym::TierPolicy::interpreter_only;
    mym::DiskConfig disk;
    disk.path = disk_file().path();
    disk.write_capacity = 16 * mym::disk::block_size;
    config.disks.push_back(disk);
    mym::Machine machine(config);

    // What an honest driver does first: a queue of eight, its three parts a
    // page apart.
    set(machine, reg_status, status_acknowledge | status_driver);
    set(machine, reg_driver_features_select, 1);
    set(machine, reg_driver_features, 1); // version 1
    set(machine, reg_status, status_acknowledge | status_driver | status_features_ok);
    set(machine, reg_queue_select, 0);
    set(machine, reg_queue_size, 8);
    set(machine, reg_queue_descriptors_low, static_cast<u32>(region));
    set(machine, reg_queue_driver_low, static_cast<u32>(region + 0x1000));
    set(machine, reg_queue_device_low, static_cast<u32>(region + 0x2000));
    set(machine, reg_queue_ready, 1);
    set(machine, reg_status,
        status_acknowledge | status_driver | status_features_ok | status_driver_ok);

    std::span<const u8> rest(data, size);
    while (!rest.empty()) {
        const u8 command = rest[0];
        rest = rest.subspan(1);
        if ((command & 1) == 0) {
            if (rest.size() < 5) {
                break;
            }
            set(machine, u64{rest[0]} % 64 * 4, mym::load_le<u32>(rest.data() + 1));
            rest = rest.subspan(5);
        } else {
            if (rest.size() < 3) {
                break;
            }
            const std::size_t offset = mym::load_le<mym::u16>(rest.data());
            const std::size_t count =
                std::min({std::size_t{rest[2]}, rest.size() - 3, region_size - offset});
            machine.write_memory(region + offset, rest.subspan(3, count));
            rest = rest.subspan(3 + count);
        }
    }
    // The machine is still one: it runs, if the host did not fail it.
    try {
        machine.step(0);
    } catch (const mym::Error&) { // NOLINT(bugprone-empty-catch): refusing is an answer
    }
    return 0;
}
