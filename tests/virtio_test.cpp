// The virtio-mmio slots and the disks in them, driven as a guest's driver
// drives them: through the registers, with a queue in guest RAM.

#include "common/sha256.hpp"
#include "core/devices/disk.hpp"
#include "core/devices/virtio.hpp"
#include "core/error.hpp"
#include "core/fdt.hpp"
#include "core/machine.hpp"
#include "core/platform.hpp"
#include "core/snapshot.hpp"
#include "device_tree.hpp"
#include "guest_code.hpp"
#include "temp_file.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

using namespace rv;
using namespace mym::virtio;
using mym::ErrorCode;
using mym::Machine;
using mym::MachineConfig;
using mym::StopReason;
using mym::TierPolicy;
using mym::u16;
using mym::u32;
using mym::u64;
using mym::u8;
using mymtest::ram_base;
using mymtest::TempFile;

namespace {

#define EXPECT_MYM_ERROR(statement, expected_code)                                                 \
    try {                                                                                          \
        statement;                                                                                 \
        ADD_FAILURE() << "expected an error";                                                      \
    } catch (const mym::Error& error) {                                                            \
        EXPECT_EQ(error.code(), expected_code);                                                    \
    }

constexpr u64 sector = mym::disk::sector_size;

/// A disk file of `sectors` sectors in which every byte says where it is:
/// byte n of sector s is s + n, cut to a byte.
std::vector<u8> patterned(u64 sectors) {
    std::vector<u8> bytes(static_cast<std::size_t>(sectors * sector));
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        bytes[index] = static_cast<u8>(index / sector + index % sector);
    }
    return bytes;
}

MachineConfig config_with(std::initializer_list<const TempFile*> files) {
    MachineConfig config = mymtest::small_config();
    config.tier_policy = TierPolicy::interpreter_only;
    for (const TempFile* const file : files) {
        mym::DiskConfig disk;
        disk.path = file->path();
        disk.read_only = true;
        config.disks.push_back(disk);
    }
    return config;
}

/// What a driver does to a slot, and where it keeps its queue.
struct Driver {
    static constexpr u32 queue_size = 8;
    static constexpr u64 descriptors = ram_base + 0x2'0000;
    static constexpr u64 available = ram_base + 0x2'1000;
    static constexpr u64 used = ram_base + 0x2'2000;
    /// Where a request's header, data and status go.
    static constexpr u64 header = ram_base + 0x3'0000;
    static constexpr u64 data = ram_base + 0x3'1000;
    static constexpr u64 status_byte = ram_base + 0x3'8000;

    explicit Driver(Machine& in, u32 slot = 0)
        : machine(in), base(mym::platform::virtio_base + mym::platform::virtio_slot_size * slot) {}

    u32 get(u64 offset) {
        u64 value = 0;
        EXPECT_TRUE(machine.bus().read(machine.hart(0), base + offset, 4, value));
        return static_cast<u32>(value);
    }
    void set(u64 offset, u32 value) {
        EXPECT_TRUE(machine.bus().write(machine.hart(0), base + offset, 4, value));
    }

    u64 offered() {
        set(reg_device_features_select, 0);
        const u64 low = get(reg_device_features);
        set(reg_device_features_select, 1);
        return low | u64{get(reg_device_features)} << 32;
    }

    /// Accepts `features` and says so. Returns whether the device agreed.
    bool negotiate(u64 features = feature_version_1) {
        set(reg_status, status_acknowledge);
        set(reg_status, status_acknowledge | status_driver);
        set(reg_driver_features_select, 0);
        set(reg_driver_features, static_cast<u32>(features));
        set(reg_driver_features_select, 1);
        set(reg_driver_features, static_cast<u32>(features >> 32));
        set(reg_status, status_acknowledge | status_driver | status_features_ok);
        return (get(reg_status) & status_features_ok) != 0;
    }

    void place_queue(u32 size = queue_size, u64 at_descriptors = descriptors,
                     u64 at_available = available, u64 at_used = used) {
        set(reg_queue_select, 0);
        set(reg_queue_size, size);
        set(reg_queue_descriptors_low, static_cast<u32>(at_descriptors));
        set(reg_queue_descriptors_high, static_cast<u32>(at_descriptors >> 32));
        set(reg_queue_driver_low, static_cast<u32>(at_available));
        set(reg_queue_driver_high, static_cast<u32>(at_available >> 32));
        set(reg_queue_device_low, static_cast<u32>(at_used));
        set(reg_queue_device_high, static_cast<u32>(at_used >> 32));
        set(reg_queue_ready, 1);
    }

    /// Everything a driver does before its first request.
    void start() {
        ASSERT_TRUE(negotiate());
        place_queue();
        set(reg_status, status_acknowledge | status_driver | status_features_ok | status_driver_ok);
    }

    template <typename T>
    void poke(u64 address, T value) {
        u8 bytes[sizeof(T)];
        mym::store_le(bytes, value);
        machine.write_memory(address, bytes);
    }
    template <typename T>
    T peek(u64 address) {
        u8 bytes[sizeof(T)];
        machine.read_memory(address, bytes);
        return mym::load_le<T>(bytes);
    }

    void describe(u16 index, u64 address, u32 length, u16 flags, u16 next = 0) {
        const u64 at = descriptors + 16 * index;
        poke<u64>(at, address);
        poke<u32>(at + 8, length);
        poke<u16>(at + 12, flags);
        poke<u16>(at + 14, next);
    }

    /// Makes the chain that begins at `head` available.
    void offer(u16 head) {
        poke<u16>(available + 4 + 2 * (offered_ % queue_size), head);
        poke<u16>(available + 2, ++offered_);
    }

    void notify() { set(reg_queue_notify, 0); }

    /// A request in three buffers, as Linux lays one out: the header, the
    /// data, and the byte for the status, which is set to what no device
    /// answers with.
    void request(u32 type, u64 at_sector, u32 length, bool device_writes_data) {
        poke<u32>(header, type);
        poke<u32>(header + 4, 0);
        poke<u64>(header + 8, at_sector);
        poke<u8>(status_byte, 0xee);
        describe(0, header, 16, descriptor_next, 1);
        describe(1, data, length, descriptor_next | (device_writes_data ? descriptor_write : 0), 2);
        describe(2, status_byte, 1, descriptor_write);
        offer(0);
        notify();
    }

    /// Reads sectors into the data buffer and returns the status.
    u8 read(u64 at_sector, u32 length) {
        request(mym::disk::request_read, at_sector, length, true);
        return peek<u8>(status_byte);
    }

    u16 used_index() { return peek<u16>(used + 2); }

    Machine& machine;
    u64 base;
    u16 offered_ = 0;
};

/// Whether the device has declared itself broken (BEH-DEV-072).
bool needs_reset(Driver& driver) {
    return (driver.get(reg_status) & status_needs_reset) != 0;
}

} // namespace

// BEH-DEV-070: a slot with no device reads as an empty one, and a slot with
// a disk as a block device.
TEST(Virtio, SlotsSayWhatTheyHold) {
    const TempFile file(patterned(4));
    Machine machine(config_with({&file}));
    Driver disk(machine, 0);
    EXPECT_EQ(disk.get(reg_magic), 0x7472'6976u);
    EXPECT_EQ(disk.get(reg_version), 2u);
    EXPECT_EQ(disk.get(reg_device_id), 2u);
    for (u32 slot = 1; slot < mym::platform::virtio_slots; ++slot) {
        Driver empty(machine, slot);
        EXPECT_EQ(empty.get(reg_magic), 0x7472'6976u);
        EXPECT_EQ(empty.get(reg_version), 2u);
        EXPECT_EQ(empty.get(reg_device_id), 0u) << "slot " << slot;
        empty.set(reg_status, status_acknowledge);
        EXPECT_EQ(empty.get(reg_status), 0u) << "there is nothing there to acknowledge";
    }
    // A register is 32 bits wide, and is not read in part.
    u64 value = 0;
    EXPECT_FALSE(machine.bus().read(machine.hart(0), disk.base + reg_status, 1, value));
    EXPECT_FALSE(machine.bus().write(machine.hart(0), disk.base + reg_status + 1, 4, 0));
}

// BEH-DEV-070, BEH-BOOT-003: the device tree describes the slots that hold a
// device, with their interrupts, and no others.
TEST(Virtio, TheDeviceTreeDescribesOccupiedSlots) {
    mym::DeviceTreeConfig config;
    config.ram_size = mym::platform::mib;
    config.virtio_devices = 2;
    const auto p = mymtest::fdt::parse(mym::build_device_tree(config));
    using mymtest::fdt::cells;
    EXPECT_EQ(p.at("/soc/virtio_mmio@10001000:compatible"), mymtest::fdt::text("virtio,mmio"));
    EXPECT_EQ(p.at("/soc/virtio_mmio@10001000:reg"), cells({0, 0x1000'1000, 0, 0x1000}));
    EXPECT_EQ(p.at("/soc/virtio_mmio@10001000:interrupts"), cells({1}));
    EXPECT_EQ(p.at("/soc/virtio_mmio@10002000:interrupts"), cells({2}));
    EXPECT_EQ(p.at("/soc/virtio_mmio@10001000:interrupt-parent"),
              p.at("/soc/plic@c000000:phandle"));
    EXPECT_EQ(p.count("/soc/virtio_mmio@10003000:reg"), 0u);

    const TempFile first(patterned(1));
    const TempFile second(patterned(1));
    Machine machine(config_with({&first, &second}));
    std::vector<u8> tree(
        static_cast<std::size_t>(ram_base + mym::platform::mib - machine.device_tree_address()));
    machine.read_memory(machine.device_tree_address(), tree);
    tree.resize(mymtest::fdt::be32(tree, 4)); // the size the tree says it has
    const auto of_machine = mymtest::fdt::parse(tree);
    EXPECT_EQ(of_machine.count("/soc/virtio_mmio@10002000:reg"), 1u);
    EXPECT_EQ(of_machine.count("/soc/virtio_mmio@10003000:reg"), 0u);
}

// BEH-DEV-071: version 1 is offered and must be accepted, nothing that was
// not offered may be, and a queue has at most 256 entries, a power of two.
TEST(Virtio, NegotiatesOnlyWhatItOffers) {
    const TempFile file(patterned(4));
    Machine machine(config_with({&file}));
    Driver driver(machine);
    const u64 offered = driver.offered();
    EXPECT_NE(offered & feature_version_1, 0u);
    EXPECT_EQ(offered & (u64{1} << 28), 0u) << "indirect descriptors";
    EXPECT_EQ(offered & (u64{1} << 29), 0u) << "the event index";
    EXPECT_EQ(offered & (u64{1} << 34), 0u) << "packed queues";

    EXPECT_FALSE(driver.negotiate(0)) << "a legacy driver";
    driver.set(reg_status, 0);
    EXPECT_FALSE(driver.negotiate(feature_version_1 | u64{1} << 28));
    driver.set(reg_status, 0);
    EXPECT_TRUE(driver.negotiate(offered));

    driver.set(reg_queue_select, 0);
    EXPECT_EQ(driver.get(reg_queue_size_max), 256u);
    driver.set(reg_queue_select, 1);
    EXPECT_EQ(driver.get(reg_queue_size_max), 0u) << "a disk has one queue";
    for (const u32 size : {0u, 3u, 512u}) {
        driver.place_queue(size);
        EXPECT_EQ(driver.get(reg_queue_ready), 0u) << "a queue of " << size;
    }
    driver.place_queue(256);
    EXPECT_EQ(driver.get(reg_queue_ready), 1u);
}

// BEH-DEV-060, BEH-DEV-062: a disk is as large as its file, read-only, of
// 512-byte sectors, and says how large a request may be.
TEST(Disk, DescribesItself) {
    const TempFile file(patterned(9));
    Machine machine(config_with({&file}));
    Driver driver(machine);
    const u64 offered = driver.offered();
    EXPECT_NE(offered & mym::disk::feature_read_only, 0u);
    EXPECT_NE(offered & mym::disk::feature_flush, 0u);
    EXPECT_EQ(offered & (u64{1} << 13), 0u) << "discard";
    EXPECT_EQ(offered & (u64{1} << 14), 0u) << "write zeroes";
    EXPECT_EQ(offered & (u64{1} << 12), 0u) << "several queues";

    const auto configuration = [&](u64 offset, unsigned size) {
        u64 value = 0;
        EXPECT_TRUE(
            machine.bus().read(machine.hart(0), driver.base + reg_config + offset, size, value));
        return value;
    };
    EXPECT_EQ(configuration(0, 8), 9u) << "the capacity, in sectors";
    EXPECT_EQ(configuration(0, 4), 9u);
    EXPECT_EQ(configuration(4, 4), 0u);
    EXPECT_EQ(configuration(8, 4), mym::disk::max_segment_size);
    EXPECT_EQ(configuration(12, 4), mym::disk::max_segments);
    EXPECT_EQ(configuration(20, 4), 512u);
    EXPECT_EQ(configuration(20, 1), 0u);
    EXPECT_EQ(configuration(21, 1), 2u);
    EXPECT_EQ(configuration(0x80, 8), 0u) << "past the configuration";
}

// BEH-DEV-060: the disks are in the slots in the order configured, and a
// machine has at most four. INT-CFG-005: a file that cannot be opened, is
// empty or is not whole sectors is refused.
TEST(Disk, AMachineHasTheDisksItIsConfiguredWith) {
    const TempFile small(patterned(1));
    const TempFile large(patterned(5));
    {
        Machine machine(config_with({&small, &large}));
        Driver first(machine, 0);
        Driver second(machine, 1);
        u64 capacity = 0;
        ASSERT_TRUE(machine.bus().read(machine.hart(0), first.base + reg_config, 8, capacity));
        EXPECT_EQ(capacity, 1u);
        ASSERT_TRUE(machine.bus().read(machine.hart(0), second.base + reg_config, 8, capacity));
        EXPECT_EQ(capacity, 5u);
    }
    EXPECT_MYM_ERROR(Machine machine(config_with({&small, &small, &small, &small, &small})),
                     ErrorCode::invalid_argument);

    MachineConfig missing = mymtest::small_config();
    missing.disks.push_back(mym::DiskConfig{small.path() + ".is-not-there", true});
    EXPECT_MYM_ERROR(Machine machine(missing), ErrorCode::host_failure);

    const TempFile empty(std::vector<u8>{});
    EXPECT_MYM_ERROR(Machine machine(config_with({&empty})), ErrorCode::invalid_image);
    const TempFile ragged(std::vector<u8>(700));
    EXPECT_MYM_ERROR(Machine machine(config_with({&ragged})), ErrorCode::invalid_image);
}

// BEH-DEV-060, BEH-DEV-065: a read gives the bytes of the file, and by the
// time the notification is done the request is in the used ring and the
// interrupt is raised.
TEST(Disk, ReadsWhatTheFileHolds) {
    const std::vector<u8> content = patterned(16);
    const TempFile file(content);
    Machine machine(config_with({&file}));
    Driver driver(machine);
    driver.start();
    EXPECT_EQ(driver.get(reg_interrupt_status), 0u);

    EXPECT_EQ(driver.read(3, 2 * 512), mym::disk::status_ok);
    std::vector<u8> got(2 * 512);
    machine.read_memory(Driver::data, got);
    EXPECT_TRUE(std::equal(got.begin(), got.end(), content.begin() + 3 * 512));
    EXPECT_EQ(driver.used_index(), 1u);
    EXPECT_EQ(driver.peek<u32>(Driver::used + 4), 0u) << "the head of the chain";
    EXPECT_EQ(driver.peek<u32>(Driver::used + 8), 2 * 512 + 1u) << "what was written";
    EXPECT_EQ(driver.get(reg_interrupt_status), interrupt_used);

    driver.set(reg_interrupt_acknowledge, interrupt_used);
    EXPECT_EQ(driver.get(reg_interrupt_status), 0u);

    // The last sector, and nothing after it.
    EXPECT_EQ(driver.read(15, 512), mym::disk::status_ok);
    machine.read_memory(Driver::data, std::span<u8>(got).first(512));
    EXPECT_TRUE(std::equal(got.begin(), got.begin() + 512, content.begin() + 15 * 512));
    EXPECT_EQ(driver.used_index(), 2u);
    EXPECT_EQ(file.contents(), content) << "BEH-DEV-061: the file is as it was";
}

// BEH-DEV-065: a driver that asks for no interrupt gets none. BEH-DEV-060:
// it may divide a request among buffers as it likes.
TEST(Disk, TakesARequestHoweverItIsDivided) {
    const std::vector<u8> content = patterned(4);
    const TempFile file(content);
    Machine machine(config_with({&file}));
    Driver driver(machine);
    driver.start();
    driver.poke<u16>(Driver::available, available_no_interrupt);

    // The header in two buffers, the data in three, the last of which also
    // holds the status.
    driver.poke<u32>(Driver::header, mym::disk::request_read);
    driver.poke<u32>(Driver::header + 4, 0);
    driver.poke<u64>(Driver::header + 0x100, 1); // the sector
    driver.describe(4, Driver::header, 8, descriptor_next, 5);
    driver.describe(5, Driver::header + 0x100, 8, descriptor_next, 1);
    driver.describe(1, Driver::data, 100, descriptor_next | descriptor_write, 7);
    driver.describe(7, Driver::data + 0x1000, 0, descriptor_next | descriptor_write, 2);
    driver.describe(2, Driver::data + 0x2000, 413, descriptor_write);
    driver.offer(4);
    driver.notify();

    std::vector<u8> got(513);
    machine.read_memory(Driver::data, std::span<u8>(got).first(100));
    machine.read_memory(Driver::data + 0x2000, std::span<u8>(got).subspan(100));
    EXPECT_TRUE(std::equal(got.begin(), got.begin() + 512, content.begin() + 512));
    EXPECT_EQ(got[512], mym::disk::status_ok);
    EXPECT_EQ(driver.peek<u32>(Driver::used + 4), 4u);
    EXPECT_EQ(driver.get(reg_interrupt_status), 0u);
}

// BEH-DEV-065: every request that is waiting is carried out by the one
// notification, in the order the driver made them available.
TEST(Disk, CarriesOutEveryRequestThatWaits) {
    const TempFile file(patterned(4));
    Machine machine(config_with({&file}));
    Driver driver(machine);
    driver.start();
    for (u16 index = 0; index < 3; ++index) {
        const u64 at = Driver::header + 0x100 * index;
        driver.poke<u32>(at, mym::disk::request_flush);
        driver.poke<u64>(at + 8, 0);
        driver.poke<u8>(at + 0x80, 0xee);
        driver.describe(static_cast<u16>(2 * index), at, 16, descriptor_next,
                        static_cast<u16>(2 * index + 1));
        driver.describe(static_cast<u16>(2 * index + 1), at + 0x80, 1, descriptor_write);
    }
    driver.offer(4);
    driver.offer(0);
    driver.offer(2);
    driver.notify();
    EXPECT_EQ(driver.used_index(), 3u);
    EXPECT_EQ(driver.peek<u32>(Driver::used + 4), 4u);
    EXPECT_EQ(driver.peek<u32>(Driver::used + 12), 0u);
    EXPECT_EQ(driver.peek<u32>(Driver::used + 20), 2u);
    for (u16 index = 0; index < 3; ++index) {
        EXPECT_EQ(driver.peek<u8>(Driver::header + 0x100 * index + 0x80), mym::disk::status_ok);
    }
}

// BEH-DEV-063: a request past the end, of part of a sector, or that writes
// to a read-only disk is an I/O error and changes nothing; a flush succeeds.
// BEH-DEV-062: a request of a type the disk does not have is unsupported.
TEST(Disk, AnswersWhatItCannotDoWithAnError) {
    const std::vector<u8> content = patterned(4);
    const TempFile file(content);
    Machine machine(config_with({&file}));
    Driver driver(machine);
    driver.start();
    driver.poke<u64>(Driver::data, 0x1122'3344'5566'7788);

    EXPECT_EQ(driver.read(4, 512), mym::disk::status_io_error) << "past the end";
    EXPECT_EQ(driver.read(3, 1024), mym::disk::status_io_error) << "across the end";
    EXPECT_EQ(driver.read(~u64{0}, 512), mym::disk::status_io_error);
    EXPECT_EQ(driver.read(u64{1} << 55, 512), mym::disk::status_io_error);
    EXPECT_EQ(driver.read(0, 100), mym::disk::status_io_error) << "part of a sector";
    EXPECT_EQ(driver.peek<u64>(Driver::data), 0x1122'3344'5566'7788u) << "nothing was read";
    EXPECT_EQ(driver.peek<u32>(Driver::used + 8), 1u) << "only the status was written";
    EXPECT_EQ(driver.read(4, 0), mym::disk::status_ok) << "nothing, at the very end";

    driver.request(mym::disk::request_write, 0, 512, false);
    EXPECT_EQ(driver.peek<u8>(Driver::status_byte), mym::disk::status_io_error);
    EXPECT_EQ(file.contents(), content);

    driver.request(mym::disk::request_flush, 0, 0, false);
    EXPECT_EQ(driver.peek<u8>(Driver::status_byte), mym::disk::status_ok);
    for (const u32 type : {8u /* get ID */, 11u /* discard */, 13u /* write zeroes */, 99u}) {
        driver.request(type, 0, 512, true);
        EXPECT_EQ(driver.peek<u8>(Driver::status_byte), mym::disk::status_unsupported);
    }
    EXPECT_FALSE(needs_reset(driver));
}

// BEH-DEV-062, BEH-DEV-063: a request may be as large as the disk says and
// no larger, however the driver makes it up.
TEST(Disk, RefusesARequestLargerThanItSaysItTakes) {
    const TempFile file(patterned(1));
    std::filesystem::resize_file(file.native(), 32 * mym::platform::mib);
    MachineConfig config = config_with({&file});
    config.ram_mib = 8;
    Machine machine(config);
    Driver driver(machine);
    driver.start();

    // Buffers of 3 MiB, all of them the same memory: the guest need not
    // have the RAM for what it asks.
    constexpr u64 big = ram_base + mym::platform::mib;
    constexpr u32 big_size = 3 * mym::platform::mib;
    const auto read_in = [&](u16 buffers) {
        driver.poke<u32>(Driver::header, mym::disk::request_read);
        driver.poke<u64>(Driver::header + 8, 0);
        driver.poke<u8>(Driver::status_byte, 0xee);
        driver.describe(0, Driver::header, 16, descriptor_next, 1);
        for (u16 index = 1; index <= buffers; ++index) {
            driver.describe(index, big, big_size, descriptor_next | descriptor_write,
                            static_cast<u16>(index + 1));
        }
        driver.describe(static_cast<u16>(buffers + 1), Driver::status_byte, 1, descriptor_write);
        driver.offer(0);
        driver.notify();
        return driver.peek<u8>(Driver::status_byte);
    };
    ASSERT_GT(u64{6} * big_size, mym::disk::max_request_size);
    ASSERT_LE(u64{5} * big_size, mym::disk::max_request_size);
    driver.poke<u64>(big, 0x1122'3344'5566'7788);
    EXPECT_EQ(read_in(6), mym::disk::status_io_error);
    EXPECT_EQ(driver.peek<u64>(big), 0x1122'3344'5566'7788u) << "nothing was read";
    EXPECT_EQ(read_in(5), mym::disk::status_ok);
    EXPECT_EQ(driver.peek<u64>(big), 0u) << "the file is zeroes there";
    EXPECT_FALSE(needs_reset(driver));
}

// BEH-DEV-072: what no driver does leaves the device needing a reset, and it
// then does nothing until it has one. BEH-DEV-073: a reset by the driver
// makes it as new.
TEST(Virtio, AHostileQueueLeavesTheDeviceNeedingAReset) {
    const std::vector<u8> content = patterned(4);
    const TempFile file(content);
    const u64 outside = ram_base + mym::platform::mib; // the first byte past RAM
    struct Case {
        const char* what;
        std::function<void(Driver&)> spoil;
    };
    const Case cases[] = {
        {"a buffer that is not RAM",
         [&](Driver& d) { d.describe(1, mym::platform::uart_base, 512, descriptor_write, 2); }},
        {"a buffer that runs off the end of RAM",
         [&](Driver& d) { d.describe(1, outside - 256, 512, descriptor_write | 1, 2); }},
        {"a buffer whose end wraps",
         [&](Driver& d) { d.describe(1, ~u64{0} - 16, 512, descriptor_write | 1, 2); }},
        {"a chain that leaves the table",
         [&](Driver& d) { d.describe(1, Driver::data, 512, descriptor_write | 1, 8); }},
        {"a chain that loops",
         [&](Driver& d) { d.describe(2, Driver::status_byte, 1, descriptor_write | 1, 1); }},
        {"a buffer to read after one to write",
         [&](Driver& d) { d.describe(2, Driver::status_byte, 1, 0); }},
        {"an indirect descriptor",
         [&](Driver& d) { d.describe(1, Driver::data, 512, descriptor_write | 1 | 4, 2); }},
        {"a head that is not in the table",
         [&](Driver& d) { d.poke<u16>(Driver::available + 4 + 2, 8); }},
        {"more made available than the queue holds",
         [&](Driver& d) { d.poke<u16>(Driver::available + 2, 1 + 9); }},
        {"a request with no room for its status",
         [&](Driver& d) {
             d.describe(1, Driver::data, 512, 0);
             d.describe(2, Driver::data, 0, 2);
         }},
        {"a request with no header",
         [&](Driver& d) { d.describe(0, Driver::header, 15, descriptor_next, 2); }},
    };
    for (const Case& test : cases) {
        SCOPED_TRACE(test.what);
        Machine machine(config_with({&file}));
        Driver driver(machine);
        driver.start();
        ASSERT_EQ(driver.read(0, 512), mym::disk::status_ok);
        driver.set(reg_interrupt_acknowledge, interrupt_used);

        // A second request like the first, made available and spoilt.
        driver.poke<u8>(Driver::status_byte, 0xee);
        driver.offer(0);
        test.spoil(driver);
        driver.notify();
        EXPECT_TRUE(needs_reset(driver));
        EXPECT_EQ(driver.get(reg_interrupt_status), interrupt_configuration);
        EXPECT_EQ(driver.used_index(), 1u) << "it was not answered";

        // It does nothing more: a good request goes unanswered.
        driver.describe(0, Driver::header, 16, descriptor_next, 1);
        driver.describe(1, Driver::data, 512, descriptor_next | descriptor_write, 2);
        driver.describe(2, Driver::status_byte, 1, descriptor_write);
        driver.poke<u16>(Driver::available + 4 + 2, 0);
        driver.poke<u16>(Driver::available + 2, 2);
        driver.notify();
        EXPECT_EQ(driver.used_index(), 1u);

        // BEH-DEV-073.
        driver.set(reg_status, 0);
        EXPECT_EQ(driver.get(reg_status), 0u);
        EXPECT_EQ(driver.get(reg_interrupt_status), 0u);
        EXPECT_EQ(driver.get(reg_queue_ready), 0u);
        driver.poke<u16>(Driver::available + 2, 0);
        Driver again(machine);
        again.start();
        EXPECT_EQ(again.read(1, 512), mym::disk::status_ok);
        EXPECT_EQ(again.used_index(), 1u) << "the device counts from the start again";
    }
}

// BEH-DEV-072: a queue that is itself not in RAM, wherever the driver said
// it was when it made the queue ready.
TEST(Virtio, AQueueOutsideRamLeavesTheDeviceNeedingAReset) {
    const TempFile file(patterned(4));
    const u64 outside = ram_base + mym::platform::mib;
    const u64 places[][3] = {
        {outside - 64, Driver::available, Driver::used},
        {Driver::descriptors, mym::platform::plic_base, Driver::used},
        {Driver::descriptors, Driver::available, ~u64{0} - 7},
        {0, 0, 0},
    };
    for (const auto& place : places) {
        Machine machine(config_with({&file}));
        Driver driver(machine);
        ASSERT_TRUE(driver.negotiate());
        driver.place_queue(Driver::queue_size, place[0], place[1], place[2]);
        driver.set(reg_status,
                   status_acknowledge | status_driver | status_features_ok | status_driver_ok);
        EXPECT_FALSE(needs_reset(driver)) << "nothing is wrong until it is used";
        driver.notify();
        EXPECT_TRUE(needs_reset(driver));
    }
}

// BEH-DEV-072: a notification means nothing before the driver is ready, for
// a queue that is not, or for one the device does not have.
TEST(Virtio, IgnoresANotificationItIsNotReadyFor) {
    const TempFile file(patterned(4));
    Machine machine(config_with({&file}));
    Driver driver(machine);
    driver.notify();
    ASSERT_TRUE(driver.negotiate());
    driver.notify();
    driver.set(reg_status,
               status_acknowledge | status_driver | status_features_ok | status_driver_ok);
    driver.notify();
    driver.set(reg_queue_notify, 1);
    driver.set(reg_queue_notify, ~u32{0});
    EXPECT_EQ(driver.get(reg_status),
              status_acknowledge | status_driver | status_features_ok | status_driver_ok);
    EXPECT_EQ(driver.get(reg_interrupt_status), 0u);
}

// BEH-DEV-073: a reset of the machine leaves a device as it was at first.
TEST(Virtio, AMachineResetResetsTheDevice) {
    const TempFile file(patterned(4));
    Machine machine(config_with({&file}));
    Driver driver(machine);
    driver.start();
    ASSERT_EQ(driver.read(0, 512), mym::disk::status_ok);
    machine.reset();
    EXPECT_EQ(driver.get(reg_status), 0u);
    EXPECT_EQ(driver.get(reg_interrupt_status), 0u);
    EXPECT_EQ(driver.get(reg_queue_ready), 0u);
    Driver again(machine);
    again.start();
    EXPECT_EQ(again.read(2, 512), mym::disk::status_ok);
}

// BEH-DEV-070: a request raises the slot's source of the interrupt
// controller, which reaches a hart that has enabled it.
TEST(Virtio, RaisesItsInterruptThroughThePlic) {
    const TempFile first(patterned(4));
    const TempFile second(patterned(4));
    Machine machine(config_with({&first, &second}));
    const auto plic = [&](u64 offset, u32 value) {
        ASSERT_TRUE(
            machine.bus().write(machine.hart(0), mym::platform::plic_base + offset, 4, value));
    };
    plic(4 * 2, 1);            // the priority of source 2: the second slot
    plic(0x2000, u32{1} << 2); // enabled for hart 0's M-mode
    Driver driver(machine, 1);
    driver.start();
    ASSERT_EQ(driver.read(0, 512), mym::disk::status_ok);
    u64 claimed = 0;
    ASSERT_TRUE(
        machine.bus().read(machine.hart(0), mym::platform::plic_base + 0x20'0004, 4, claimed));
    EXPECT_EQ(claimed, 2u);
}

// BEH-DEV-067, BEH-RUN-001, BEH-RUN-003: a disk file the host can no longer
// read ends the slice with the host error, the guest is given no answer, and
// the machine runs no further. INT-SNAP-005: nor is it snapshotted.
TEST(Disk, AFileTheHostCannotReadEndsTheSlice) {
    const TempFile file(patterned(8));
    Machine machine(config_with({&file}));
    Driver driver(machine);
    driver.start();
    ASSERT_EQ(driver.read(7, 512), mym::disk::status_ok);

    std::filesystem::resize_file(file.native(), 4 * 512);
    EXPECT_EQ(driver.read(7, 512), 0xee) << "no answer was made of it";
    EXPECT_EQ(driver.used_index(), 1u);
    const mym::RunResult result = machine.run(10);
    EXPECT_EQ(result.reason, StopReason::host_error);
    EXPECT_EQ(result.ticks, 0u);
    EXPECT_MYM_ERROR(machine.run(10), ErrorCode::invalid_state);
    EXPECT_MYM_ERROR(machine.step(0), ErrorCode::invalid_state);
    EXPECT_MYM_ERROR(machine.snapshot(), ErrorCode::invalid_state);

    machine.reset();
    EXPECT_EQ(machine.run(1).reason, StopReason::budget_exhausted) << "a reset is a new start";
}

// IMP-VIO-003, BEH-DET-001, BEH-DEV-065: what a disk writes to RAM is seen
// by code the hart goes on to run there, whichever tier runs it. The guest
// calls a function many times, has the disk read a sector over it, and calls
// it again.
TEST(Disk, WhatItReadsIntoRamReplacesCompiledCode) {
    // The function the disk holds: return 77.
    std::vector<u8> content(512);
    const std::vector<u8> replacement = mymtest::bytes_of({li(a0, 77), jalr(zero, ra, 0)});
    std::copy(replacement.begin(), replacement.end(), content.begin());
    const TempFile file(content);

    constexpr u64 function = ram_base + 0x1'0000;
    constexpr u32 calls = 300;
    std::vector<MachineConfig> policies;
    MachineConfig config = config_with({&file});
    config.instructions_per_tick = 1;
    policies.push_back(config);
    if (mym::has_jit()) {
        config.tier_policy = TierPolicy::jit_forced;
        policies.push_back(config);
        config.tier_policy = TierPolicy::automatic;
        config.jit_threshold = 1;
        config.jit_threads = 1;
        policies.push_back(config);
    }
    std::vector<u64> digests;
    for (const MachineConfig& policy : policies) {
        Machine machine(policy);
        mymtest::load_program(machine, {
                                           lui(s0, 0x10001), // the first slot
                                           auipc(s1, 0x10),  // the function
                                           addi(s1, s1, -4),
                                           li(a2, calls),
                                           jalr(ra, s1, 0), // the loop
                                           add(a3, a3, a0),
                                           addi(a2, a2, -1),
                                           bne(a2, zero, -12),
                                           sw(zero, s0, 0x50), // notify queue 0
                                           jalr(ra, s1, 0),
                                           add(a3, a3, a0),
                                           lui(t0, 0x100), // power off
                                           lui(t1, 5),
                                           addi(t1, t1, 0x555),
                                           sw(t1, t0, 0),
                                           spin(),
                                       });
        mymtest::load_program(machine, {li(a0, 11), jalr(zero, ra, 0)}, function);
        Driver driver(machine);
        driver.start();
        // A request for sector 0, to be read over the function, which the
        // guest's notification sets off.
        driver.poke<u32>(Driver::header, mym::disk::request_read);
        driver.poke<u64>(Driver::header + 8, 0);
        driver.describe(0, Driver::header, 16, descriptor_next, 1);
        driver.describe(1, function, 512, descriptor_next | descriptor_write, 2);
        driver.describe(2, Driver::status_byte, 1, descriptor_write);
        driver.poke<u16>(Driver::available + 4, 0);
        driver.poke<u16>(Driver::available + 2, 1);

        mym::RunResult result;
        for (u32 slices = 0; slices < 100; ++slices) {
            result = machine.run(97);
            if (result.reason != StopReason::budget_exhausted) {
                break;
            }
        }
        ASSERT_EQ(result.reason, StopReason::power_off);
        EXPECT_EQ(machine.hart(0).x[a3], calls * 11 + 77u)
            << "tier policy " << static_cast<u32>(policy.tier_policy);
        EXPECT_EQ(driver.peek<u8>(Driver::status_byte), mym::disk::status_ok);
        digests.push_back(machine.digest(true));
    }
    for (const u64 digest : digests) {
        EXPECT_EQ(digest, digests.front());
    }
}

// --- The delta ---------------------------------------------------------------

namespace {

/// A machine with one disk that the guest may write.
MachineConfig writable_config(const TempFile& file, bool commit = false,
                              u64 capacity = mym::disk::default_write_capacity) {
    MachineConfig config = mymtest::small_config();
    config.tier_policy = TierPolicy::interpreter_only;
    mym::DiskConfig disk;
    disk.path = file.path();
    disk.commit = commit;
    disk.write_capacity = capacity;
    config.disks.push_back(disk);
    return config;
}

/// Writes `bytes` at a sector, as a guest does, and returns the status.
u8 write_at(Driver& driver, u64 at_sector, const std::vector<u8>& bytes) {
    driver.machine.write_memory(Driver::data, bytes);
    driver.request(mym::disk::request_write, at_sector, static_cast<u32>(bytes.size()), false);
    return driver.peek<u8>(Driver::status_byte);
}

/// Reads `length` bytes at a sector, as a guest does.
std::vector<u8> read_at(Driver& driver, u64 at_sector, u32 length) {
    EXPECT_EQ(driver.read(at_sector, length), mym::disk::status_ok);
    std::vector<u8> bytes(length);
    driver.machine.read_memory(Driver::data, bytes);
    return bytes;
}

/// The whole of a disk as the guest sees it.
std::vector<u8> all_of(Driver& driver, u64 sectors) {
    std::vector<u8> bytes;
    for (u64 at = 0; at < sectors; ++at) {
        const std::vector<u8> one = read_at(driver, at, 512);
        bytes.insert(bytes.end(), one.begin(), one.end());
    }
    return bytes;
}

} // namespace

// BEH-DEV-061, BEH-DEV-062, IMP-DISK-002: what the guest writes it reads
// again, the rest is what the file holds, and the file is not changed.
TEST(Disk, WhatTheGuestWritesGoesToTheDelta) {
    const std::vector<u8> content = patterned(40);
    const TempFile file(content);
    Machine machine(writable_config(file));
    Driver driver(machine);
    EXPECT_EQ(driver.offered() & mym::disk::feature_read_only, 0u);
    driver.start();

    // A sector and a half... is not a request; a sector in the middle of a
    // block is, and so are three that cross from one block into the next.
    std::vector<u8> expected = content;
    const auto put = [&](u64 at_sector, std::size_t sectors, u8 value) {
        const std::vector<u8> bytes(sectors * 512, value);
        EXPECT_EQ(write_at(driver, at_sector, bytes), mym::disk::status_ok);
        std::copy(bytes.begin(), bytes.end(),
                  expected.begin() + static_cast<std::ptrdiff_t>(at_sector * 512));
    };
    put(3, 1, 0xa1);
    EXPECT_EQ(machine.disk(0).delta_blocks(), 1u);
    put(14, 3, 0xb2); // sectors 14 and 15 are in block 1, sector 16 in block 2
    EXPECT_EQ(machine.disk(0).delta_blocks(), 3u);
    put(3, 1, 0xc3);   // over what was written before
    put(24, 16, 0xd4); // two whole blocks
    EXPECT_EQ(machine.disk(0).delta_blocks(), 5u);
    EXPECT_EQ(all_of(driver, 40), expected);
    // A read across blocks that are in the delta and blocks that are not.
    EXPECT_EQ(read_at(driver, 0, 40 * 512), expected);
    EXPECT_EQ(file.contents(), content) << "the file is as it was";

    driver.request(mym::disk::request_flush, 0, 0, false);
    EXPECT_EQ(driver.peek<u8>(Driver::status_byte), mym::disk::status_ok);
    EXPECT_EQ(file.contents(), content) << "BEH-DEV-063: a flush reaches no file";
}

// BEH-DEV-060: a disk need not be whole blocks, and its last sectors are
// written and read like any others.
TEST(Disk, WritesTheLastSectorsOfADiskThatIsNotWholeBlocks) {
    const std::vector<u8> content = patterned(11);
    const TempFile file(content);
    Machine machine(writable_config(file, true));
    Driver driver(machine);
    driver.start();
    EXPECT_EQ(write_at(driver, 10, std::vector<u8>(512, 0x5a)), mym::disk::status_ok);
    EXPECT_EQ(write_at(driver, 10, std::vector<u8>(1024, 0x5a)), mym::disk::status_io_error);
    std::vector<u8> expected = content;
    std::fill(expected.begin() + 10 * 512, expected.end(), u8{0x5a});
    EXPECT_EQ(all_of(driver, 11), expected);
    machine.commit_disk(0);
    EXPECT_EQ(file.contents(), expected) << "and the file is no longer than it was";
}

// BEH-DEV-063: a write past the end or of part of a sector is an I/O error
// and changes nothing.
TEST(Disk, RefusesAWriteItCannotMake) {
    const std::vector<u8> content = patterned(8);
    const TempFile file(content);
    Machine machine(writable_config(file));
    Driver driver(machine);
    driver.start();
    EXPECT_EQ(write_at(driver, 8, std::vector<u8>(512, 1)), mym::disk::status_io_error);
    EXPECT_EQ(write_at(driver, 7, std::vector<u8>(1024, 1)), mym::disk::status_io_error);
    EXPECT_EQ(write_at(driver, 0, std::vector<u8>(100, 1)), mym::disk::status_io_error);
    EXPECT_EQ(write_at(driver, ~u64{0}, std::vector<u8>(512, 1)), mym::disk::status_io_error);
    EXPECT_EQ(write_at(driver, 8, {}), mym::disk::status_ok) << "nothing, at the very end";
    EXPECT_EQ(machine.disk(0).delta_blocks(), 0u);
    EXPECT_EQ(all_of(driver, 8), content);
}

// BEH-DEV-064: a delta holds no more blocks than the write capacity allows.
// A write that would take it past that changes nothing; one to blocks it
// already holds always succeeds.
TEST(Disk, ADeltaGrowsNoFurtherThanItsCapacity) {
    const std::vector<u8> content = patterned(64);
    const TempFile file(content);
    Machine machine(writable_config(file, false, 2 * mym::disk::block_size));
    Driver driver(machine);
    driver.start();

    EXPECT_EQ(write_at(driver, 0, std::vector<u8>(3 * 4096, 7)), mym::disk::status_io_error)
        << "three blocks at once";
    EXPECT_EQ(machine.disk(0).delta_blocks(), 0u);
    EXPECT_EQ(write_at(driver, 0, std::vector<u8>(512, 1)), mym::disk::status_ok);
    EXPECT_EQ(write_at(driver, 40, std::vector<u8>(512, 2)), mym::disk::status_ok);
    EXPECT_EQ(write_at(driver, 56, std::vector<u8>(512, 3)), mym::disk::status_io_error);
    // One block it holds and one it does not: none of it is written.
    EXPECT_EQ(write_at(driver, 7, std::vector<u8>(1024, 4)), mym::disk::status_io_error);
    EXPECT_EQ(machine.disk(0).delta_blocks(), 2u);
    EXPECT_EQ(write_at(driver, 1, std::vector<u8>(7 * 512, 5)), mym::disk::status_ok);
    EXPECT_EQ(write_at(driver, 47, std::vector<u8>(512, 6)), mym::disk::status_ok);

    std::vector<u8> expected = content;
    std::fill_n(expected.begin(), 512, u8{1});
    std::fill_n(expected.begin() + 512, 7 * 512, u8{5});
    std::fill_n(expected.begin() + 40 * 512, 512, u8{2});
    std::fill_n(expected.begin() + 47 * 512, 512, u8{6});
    EXPECT_EQ(all_of(driver, 64), expected);

    // No capacity at all: every write fails, and reads go on.
    Machine none(writable_config(file, false, 0));
    Driver other(none);
    other.start();
    EXPECT_EQ(write_at(other, 0, std::vector<u8>(512, 1)), mym::disk::status_io_error);
    EXPECT_EQ(read_at(other, 0, 512), std::vector<u8>(content.begin(), content.begin() + 512));
}

// BEH-DEV-061, BEH-DEV-073: a reset of the machine, or of the device by its
// driver, keeps what the guest wrote, as a reboot keeps what is on a disk.
TEST(Disk, KeepsItsDeltaAcrossAReset) {
    const TempFile file(patterned(8));
    Machine machine(writable_config(file));
    Driver driver(machine);
    driver.start();
    const std::vector<u8> written(512, 0x77);
    ASSERT_EQ(write_at(driver, 5, written), mym::disk::status_ok);
    machine.reset();
    Driver again(machine);
    again.start();
    EXPECT_EQ(read_at(again, 5, 512), written);
    again.set(reg_status, 0);
    Driver third(machine);
    third.start();
    EXPECT_EQ(read_at(third, 5, 512), written);
}

// INT-CFG-005: a disk is read-only or may be committed, not both; its
// capacity is whole blocks; and its file is opened for writing only if it
// may be committed.
TEST(Disk, IsConfiguredAsADiskCanBe) {
    const TempFile file(patterned(8));
    MachineConfig both = writable_config(file, true);
    both.disks[0].read_only = true;
    EXPECT_MYM_ERROR(Machine machine(both), ErrorCode::invalid_argument);
    EXPECT_MYM_ERROR(Machine machine(writable_config(file, false, 4097)),
                     ErrorCode::invalid_argument);
    MachineConfig read_only = writable_config(file, false, 4097);
    read_only.disks[0].read_only = true;
    EXPECT_NO_THROW(Machine machine(read_only)) << "its capacity is not looked at";

    // A file that cannot be written is a disk all the same, unless it is to
    // be committed. Whoever may write any file is not asked.
    std::filesystem::permissions(file.native(), std::filesystem::perms::owner_read);
    const bool can_write_anyway = std::ofstream(file.native(), std::ios::app).is_open();
    EXPECT_NO_THROW(Machine machine(writable_config(file)));
    if (!can_write_anyway) {
        EXPECT_MYM_ERROR(Machine machine(writable_config(file, true)), ErrorCode::host_failure);
    }
    std::filesystem::permissions(file.native(), std::filesystem::perms::owner_all);
}

// BEH-DEV-066, INT-DISK-001, IMP-DISK-003: a commit writes the delta into
// the file and empties it, the guest sees no change, and it is made in any
// state but after a fatal error.
TEST(Disk, ACommitWritesTheDeltaIntoTheFile) {
    const std::vector<u8> content = patterned(40);
    const TempFile file(content);
    Machine machine(writable_config(file, true, 4 * mym::disk::block_size));
    Driver driver(machine);
    driver.start();
    machine.commit_disk(0);
    EXPECT_EQ(file.contents(), content) << "an empty delta writes nothing";

    std::vector<u8> expected = content;
    ASSERT_EQ(write_at(driver, 9, std::vector<u8>(512, 0xe1)), mym::disk::status_ok);
    ASSERT_EQ(write_at(driver, 30, std::vector<u8>(3 * 512, 0xe2)), mym::disk::status_ok);
    std::fill_n(expected.begin() + 9 * 512, 512, u8{0xe1});
    std::fill_n(expected.begin() + 30 * 512, 3 * 512, u8{0xe2});
    EXPECT_EQ(file.contents(), content);
    machine.commit_disk(0);
    EXPECT_EQ(file.contents(), expected);
    EXPECT_EQ(machine.disk(0).delta_blocks(), 0u);
    EXPECT_EQ(all_of(driver, 40), expected) << "the guest sees what it saw";

    // The capacity is all there again.
    EXPECT_EQ(write_at(driver, 0, std::vector<u8>(4 * 4096, 0xe3)), mym::disk::status_ok);
    EXPECT_MYM_ERROR(machine.commit_disk(1), ErrorCode::invalid_argument);

    // After a power-off, which is when a frontend will want it.
    mymtest::load_program(machine,
                          {lui(t0, 0x100), lui(t1, 5), addi(t1, t1, 0x555), sw(t1, t0, 0), spin()});
    machine.reset();
    ASSERT_EQ(machine.run(100).reason, StopReason::power_off);
    machine.commit_disk(0);
    std::fill_n(expected.begin(), 4 * 4096, u8{0xe3});
    EXPECT_EQ(file.contents(), expected);

    // A disk that is not to be committed is not, and a read-only one has
    // nothing to commit.
    Machine other(writable_config(file));
    EXPECT_MYM_ERROR(other.commit_disk(0), ErrorCode::invalid_state);
    Machine read_only(config_with({&file}));
    EXPECT_MYM_ERROR(read_only.commit_disk(0), ErrorCode::invalid_state);
}

// IMP-DISK-005: the state digest covers what the guest wrote to a disk, and
// nothing of a disk it did not write to.
TEST(Disk, TheStateDigestCoversTheDelta) {
    const TempFile file(patterned(16));
    const TempFile other_file(std::vector<u8>(16 * 512, 0x99));
    Machine untouched(writable_config(file));
    Machine same_but_for_the_file(writable_config(other_file));
    EXPECT_EQ(untouched.digest(true), same_but_for_the_file.digest(true))
        << "a disk file is an input, as an image is";

    const auto digest_after = [&](u64 at_sector, u8 value) {
        Machine machine(writable_config(file));
        Driver driver(machine);
        driver.start();
        EXPECT_EQ(write_at(driver, at_sector, std::vector<u8>(512, value)), mym::disk::status_ok);
        driver.set(reg_status, 0); // the device as it was; only the delta differs
        return machine.digest(true);
    };
    EXPECT_EQ(digest_after(3, 1), digest_after(3, 1));
    EXPECT_NE(digest_after(3, 1), digest_after(3, 2));
    EXPECT_NE(digest_after(3, 1), digest_after(11, 1));
}

// --- Snapshots ---------------------------------------------------------------

namespace {

/// What a restore is told: the files, in order.
MachineConfig host_with(std::initializer_list<const TempFile*> files, bool commit = false) {
    MachineConfig host;
    host.tier_policy = TierPolicy::interpreter_only;
    for (const TempFile* const file : files) {
        mym::DiskConfig disk;
        disk.path = file->path();
        disk.commit = commit;
        host.disks.push_back(disk);
    }
    return host;
}

} // namespace

// INT-SNAP-001, INT-SNAP-006, INT-SNAP-007, IMP-DISK-004, VER-DET-003: a
// snapshot holds a disk's delta and its device, and a machine restored from
// it beside the same file has the disk the original had. It holds no path.
TEST(Disk, ASnapshotHoldsTheDeltaAndNotTheFile) {
    const std::vector<u8> content = patterned(40);
    const TempFile file(content);
    const TempFile read_only_file(patterned(4));
    MachineConfig config = writable_config(file, false, 8 * mym::disk::block_size);
    mym::DiskConfig second;
    second.path = read_only_file.path();
    second.read_only = true;
    config.disks.push_back(second);
    Machine machine(config);
    Driver driver(machine);
    driver.start();
    ASSERT_EQ(write_at(driver, 2, std::vector<u8>(512, 0x31)), mym::disk::status_ok);
    ASSERT_EQ(write_at(driver, 20, std::vector<u8>(8 * 512, 0x32)), mym::disk::status_ok);
    const std::vector<u8> seen = all_of(driver, 40);

    const std::vector<u8> snapshot = machine.snapshot();
    const std::string path = file.path();
    EXPECT_EQ(std::search(snapshot.begin(), snapshot.end(), path.begin(), path.end()),
              snapshot.end())
        << "INT-SNAP-002: a path means nothing on another host";
    EXPECT_EQ(machine.snapshot(), snapshot) << "taking one changes nothing";

    const std::unique_ptr<Machine> copy =
        Machine::restore(snapshot, host_with({&file, &read_only_file}));
    EXPECT_EQ(copy->digest(true), machine.digest(true));
    EXPECT_EQ(copy->disk(0).delta_blocks(), machine.disk(0).delta_blocks());
    EXPECT_TRUE(copy->disk(1).config().read_only) << "the snapshot says which disks are";
    EXPECT_EQ(copy->disk(0).config().write_capacity, 8 * mym::disk::block_size);
    // The device is where its driver left it: the queue is ready, and the
    // next request is the next.
    Driver copied(*copy);
    copied.offered_ = driver.offered_;
    EXPECT_EQ(copied.get(reg_queue_ready), 1u);
    EXPECT_EQ(all_of(copied, 40), seen);
    EXPECT_EQ(copied.used_index(), driver.used_index() + 40);
    EXPECT_EQ(write_at(copied, 0, std::vector<u8>(7 * 4096, 1)), mym::disk::status_io_error)
        << "and its capacity is as much used";
}

// INT-SNAP-006, INT-DISK-003: a restore names a file for each disk, and one
// that is not the file the snapshot was taken with is refused: by how many
// there are, by its size, and by its digest. A commit makes a file another.
TEST(Disk, ARestoreWantsTheFilesTheSnapshotWasTakenWith) {
    const std::vector<u8> content = patterned(16);
    const TempFile file(content);
    Machine machine(writable_config(file, true));
    Driver driver(machine);
    driver.start();
    ASSERT_EQ(write_at(driver, 1, std::vector<u8>(512, 0x41)), mym::disk::status_ok);
    const std::vector<u8> snapshot = machine.snapshot();

    EXPECT_MYM_ERROR(Machine::restore(snapshot, host_with({})), ErrorCode::disk_mismatch);
    EXPECT_MYM_ERROR(Machine::restore(snapshot, host_with({&file, &file})),
                     ErrorCode::disk_mismatch);
    const TempFile shorter(patterned(8));
    EXPECT_MYM_ERROR(Machine::restore(snapshot, host_with({&shorter})), ErrorCode::disk_mismatch);
    std::vector<u8> altered = content;
    altered[5000] ^= 1;
    const TempFile other(altered);
    EXPECT_MYM_ERROR(Machine::restore(snapshot, host_with({&other})), ErrorCode::disk_mismatch);
    const TempFile same(content);
    EXPECT_NO_THROW(Machine::restore(snapshot, host_with({&same})))
        << "a copy of the file is the file";
    MachineConfig missing = host_with({&file});
    missing.disks[0].path += ".is-not-there";
    EXPECT_MYM_ERROR(Machine::restore(snapshot, missing), ErrorCode::host_failure);

    // Whoever restores says whether a disk may be committed.
    {
        const std::unique_ptr<Machine> copy = Machine::restore(snapshot, host_with({&same}, true));
        copy->commit_disk(0);
        EXPECT_NE(same.contents(), content);
        EXPECT_MYM_ERROR(Machine::restore(snapshot, host_with({&same})),
                         ErrorCode::disk_mismatch); // INT-DISK-003
        // And the machine that committed knows its file is another now.
        EXPECT_NO_THROW(Machine::restore(copy->snapshot(), host_with({&same})));
    }
    EXPECT_NO_THROW(Machine::restore(snapshot, host_with({&file})));
}

// INT-SNAP-007: a disk file that cannot be read fails the snapshot, and the
// machine is as it was.
TEST(Disk, ASnapshotFailsIfADiskFileCannotBeRead) {
    const TempFile file(patterned(16));
    Machine machine(writable_config(file));
    std::filesystem::resize_file(file.native(), 4 * 512);
    EXPECT_MYM_ERROR(machine.snapshot(), ErrorCode::host_failure);
    EXPECT_EQ(machine.run(1).reason, StopReason::budget_exhausted);
}

// INT-SNAP-004, IMP-SNAP-004, IMP-DISK-004: a snapshot of a machine with a
// disk, damaged anywhere in what it says of the disk, is refused or makes a
// machine, and a machine it makes can be used.
TEST(Disk, ADamagedSnapshotOfADiskIsRefusedOrMakesAMachine) {
    const TempFile file(patterned(16));
    Machine machine(writable_config(file, false, 4 * mym::disk::block_size));
    Driver driver(machine);
    driver.start();
    ASSERT_EQ(write_at(driver, 1, std::vector<u8>(512, 0x51)), mym::disk::status_ok);
    ASSERT_EQ(write_at(driver, 15, std::vector<u8>(512, 0x52)), mym::disk::status_ok);
    const std::vector<u8> snapshot = machine.snapshot();

    const auto try_restore = [&](const std::vector<u8>& bytes) {
        try {
            const std::unique_ptr<Machine> copy = Machine::restore(bytes, host_with({&file}));
            Driver copied(*copy);
            copied.set(reg_queue_notify, 0);
            copy->step(0);
            copy->digest(true);
        } catch (const mym::Error& error) {
            EXPECT_TRUE(error.code() == ErrorCode::invalid_snapshot ||
                        error.code() == ErrorCode::disk_mismatch ||
                        error.code() == ErrorCode::invalid_argument)
                << error.what();
        }
    };
    // The configuration's part: the section is the first, after the header.
    const std::size_t configuration = mym::snapshot::header_size;
    for (std::size_t at = configuration; at < configuration + 16 + 16 + 4 + 9; ++at) {
        for (const u8 flip : {u8{0x01}, u8{0x80}, u8{0xff}}) {
            std::vector<u8> damaged = snapshot;
            damaged[at] ^= flip;
            try_restore(damaged);
        }
    }
    // The disk's section, but for the bytes of its blocks.
    const u8 tag[] = {'V', 'I', 'R', 'T'};
    const std::size_t section = static_cast<std::size_t>(
        std::search(snapshot.begin(), snapshot.end(), std::begin(tag), std::end(tag)) -
        snapshot.begin());
    ASSERT_LT(section, snapshot.size());
    for (std::size_t at = section; at < section + 16 + 102 + 48 + 8; ++at) {
        for (const u8 flip : {u8{0x01}, u8{0x80}, u8{0xff}}) {
            std::vector<u8> damaged = snapshot;
            damaged[at] ^= flip;
            try_restore(damaged);
        }
    }
    // Its blocks out of order, and one outside the disk.
    const std::size_t first_block = section + 16 + 102 + 48;
    std::vector<u8> damaged = snapshot;
    mym::store_le<u64>(damaged.data() + first_block, 3);
    EXPECT_MYM_ERROR(Machine::restore(damaged, host_with({&file})), ErrorCode::invalid_snapshot);
    damaged = snapshot;
    mym::store_le<u64>(damaged.data() + first_block + 8 + 4096, 2);
    EXPECT_MYM_ERROR(Machine::restore(damaged, host_with({&file})), ErrorCode::invalid_snapshot);
    damaged = snapshot;
    mym::store_le<u64>(damaged.data() + first_block - 8, 5);
    EXPECT_MYM_ERROR(Machine::restore(damaged, host_with({&file})), ErrorCode::invalid_snapshot);
    // As it was written, it is a snapshot.
    EXPECT_NO_THROW(Machine::restore(snapshot, host_with({&file})));
}

// IMP-DISK-006: the digest a disk file is known by is SHA-256, as the
// standard's own examples give it, however the bytes arrive.
TEST(Disk, DigestsWithSha256) {
    const auto hex = [](const mym::Sha256::Value& value) {
        std::string text;
        for (const u8 byte : value) {
            text += "0123456789abcdef"[byte >> 4];
            text += "0123456789abcdef"[byte & 15];
        }
        return text;
    };
    mym::Sha256 empty;
    EXPECT_EQ(hex(empty.finish()),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    mym::Sha256 abc;
    abc.add(reinterpret_cast<const u8*>("abc"), 3);
    EXPECT_EQ(hex(abc.finish()),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    // A million of the letter a, in pieces that fit a block in no way.
    mym::Sha256 million;
    const std::vector<u8> letters(1000, 'a');
    for (std::size_t added = 0, piece = 1; added < 1'000'000; piece = piece % 997 + 1) {
        const std::size_t count = std::min(piece, 1'000'000 - added);
        million.add(letters.data(), count);
        added += count;
    }
    EXPECT_EQ(hex(million.finish()),
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}
