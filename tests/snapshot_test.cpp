// Snapshots (INT-SNAP, IMP-SNAP): that a machine made from one is the
// machine it was taken of and goes on as that one would, whatever tier runs
// either; what is and is not in one; and that one which is malformed is
// refused and nothing worse.

#include "core/error.hpp"
#include "core/snapshot.hpp"
#include "guest_code.hpp"
#include "random_program.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using namespace rv;
using mym::ErrorCode;
using mym::Hart;
using mym::Machine;
using mym::MachineConfig;
using mym::RunResult;
using mym::StopReason;
using mym::TierPolicy;
using mym::u32;
using mym::u64;
using mym::u8;
using mymtest::bytes_of;
using mymtest::PageTables;
using mymtest::ram_base;
using mymtest::TestMachine;

namespace {

namespace csr = mym::csr;

#define EXPECT_MYM_ERROR(statement, expected_code)                                                 \
    try {                                                                                          \
        statement;                                                                                 \
        ADD_FAILURE() << "expected an error";                                                      \
    } catch (const mym::Error& error) {                                                            \
        EXPECT_EQ(error.code(), expected_code);                                                    \
    }

/// The tier policies this build can run, each as what a restore is told of
/// the host's choices.
std::vector<MachineConfig> policies() {
    MachineConfig config = mymtest::small_config();
    config.instructions_per_tick = 1;
    config.tier_policy = TierPolicy::interpreter_only;
    std::vector<MachineConfig> all{config};
    if (mym::has_jit()) {
        config.jit_cache_kib = 128;
        config.tier_policy = TierPolicy::jit_forced;
        all.push_back(config);
        config.tier_policy = TierPolicy::automatic;
        config.jit_threshold = 1;
        config.jit_threads = 1;
        all.push_back(config);
    }
    return all;
}

/// A machine that reads no JIT, which is the cheapest to make.
MachineConfig interpreted() {
    MachineConfig config;
    config.tier_policy = TierPolicy::interpreter_only;
    return config;
}

/// Runs `total` ticks in slices and returns the digest, RAM included, at
/// every slice boundary.
std::vector<u64> digests_of(Machine& machine, u64 total) {
    static constexpr u64 slices[] = {1, 3, 64, 2, 7, 1, 257, 5, 11, 100};
    std::vector<u64> digests;
    u64 done = 0;
    for (std::size_t index = 0; done < total; ++index) {
        const u64 slice = slices[index % std::size(slices)];
        const RunResult result = machine.run(slice);
        done += slice;
        digests.push_back(machine.digest(true));
        if (result.reason != StopReason::budget_exhausted && result.reason != StopReason::idle) {
            break;
        }
    }
    return digests;
}

// --- Round trips ------------------------------------------------------------------

// INT-SNAP-001, INT-SNAP-003, VER-DET-003, IMP-SNAP-001: a machine made from
// a snapshot has the state the snapshot was taken in, and from there on
// reaches the same state at every slice boundary as the original does,
// whichever tier ran the original and whichever runs the copy.
TEST(Snapshot, ARestoredMachineGoesOnAsTheOriginal) {
    for (u64 seed = 1; seed <= 3; ++seed) {
        const std::vector<u8> choices = mymtest::random_choices(seed, 4096);
        const std::vector<u8> code = mymtest::random_code(choices, 160);
        std::vector<u64> reference;
        for (const MachineConfig& original : policies()) {
            Machine machine(original);
            mymtest::load_random_program(machine, code, seed);
            digests_of(machine, 300 + 37 * seed);
            const std::vector<u8> snapshot = machine.snapshot();
            const u64 taken = machine.digest(true);
            const std::vector<u64> went_on = digests_of(machine, 600);
            if (reference.empty()) {
                reference = went_on;
            }
            ASSERT_EQ(went_on, reference) << "the tiers disagree, which is not this test's";

            for (const MachineConfig& host : policies()) {
                const std::unique_ptr<Machine> restored = Machine::restore(snapshot, host);
                SCOPED_TRACE("seed " + std::to_string(seed) + ", from tier policy " +
                             std::to_string(static_cast<u32>(original.tier_policy)) + " to " +
                             std::to_string(static_cast<u32>(host.tier_policy)));
                EXPECT_EQ(restored->digest(true), taken);
                EXPECT_EQ(digests_of(*restored, 600), reference);
                // And a snapshot of the copy is the snapshot.
                if (host.tier_policy == TierPolicy::interpreter_only) {
                    EXPECT_EQ(Machine::restore(snapshot, host)->snapshot(), snapshot);
                }
            }
        }
    }
}

// INT-SNAP-001: the configuration is in the snapshot, and what the host
// chooses is not.
TEST(Snapshot, HoldsTheConfiguration) {
    MachineConfig config;
    config.hart_count = 3;
    config.ram_mib = 2;
    config.instructions_per_tick = 7;
    config.tier_policy = TierPolicy::interpreter_only;
    Machine machine(config);
    const std::vector<u8> snapshot = machine.snapshot();

    MachineConfig host; // one hart and 256 MiB, which are not what it takes
    host.tier_policy = TierPolicy::interpreter_only;
    const std::unique_ptr<Machine> restored = Machine::restore(snapshot, host);
    EXPECT_EQ(restored->config().hart_count, 3u);
    EXPECT_EQ(restored->config().ram_mib, 2u);
    EXPECT_EQ(restored->config().instructions_per_tick, 7u);
    EXPECT_EQ(restored->config().tier_policy, TierPolicy::interpreter_only);
    EXPECT_EQ(restored->digest(true), machine.digest(true));
    if (mym::has_jit()) {
        host.tier_policy = TierPolicy::jit_forced;
        EXPECT_NE(Machine::restore(snapshot, host)->jit(), nullptr);
    }
}

// IMP-SNAP-002: RAM that holds nothing is not stored, so a snapshot is the
// size of what the machine has used and not of what it has.
TEST(Snapshot, StoresOnlyRamThatHoldsSomething) {
    MachineConfig config = interpreted();
    config.ram_mib = 64;
    Machine machine(config);
    const std::size_t empty = machine.snapshot().size();
    EXPECT_LT(empty, std::size_t{256} << 10);

    std::vector<u8> page(4096, 0x5a);
    machine.write_memory(ram_base + (u64{17} << 20), page);
    machine.write_memory(ram_base + (u64{40} << 20) + 0x3000, page);
    const std::vector<u8> snapshot = machine.snapshot();
    EXPECT_LT(snapshot.size(), empty + std::size_t{3} * 4096);
    EXPECT_GE(snapshot.size(), empty + std::size_t{2} * 4096);

    // Zeroes written are as good as nothing written.
    std::fill(page.begin(), page.end(), u8{0});
    machine.write_memory(ram_base + (u64{17} << 20), page);
    EXPECT_LT(machine.snapshot().size(), snapshot.size());

    const std::unique_ptr<Machine> restored = Machine::restore(snapshot, interpreted());
    u8 byte = 0;
    restored->read_memory(ram_base + (u64{40} << 20) + 0x3fff, {&byte, 1});
    EXPECT_EQ(byte, 0x5a);
    restored->read_memory(ram_base + (u64{40} << 20) + 0x4000, {&byte, 1});
    EXPECT_EQ(byte, 0);
}

// INT-SNAP-003, IMP-SNAP-005, IMP-MEM-009: what the software TLBs hold decides when the
// page tables are next consulted, which a guest that changes them without a
// fence can see; so it is in the snapshot.
TEST(Snapshot, KeepsCachedTranslations) {
    constexpr u64 tables = ram_base + 0x10000;
    constexpr u64 data = ram_base + 0x8000;
    constexpr u64 data_address = 0x4000'0000;
    TestMachine m({ld(a0, s0, 0), ld(a1, s0, 0), spin()});
    PageTables pages(m, tables);
    pages.map(ram_base, ram_base, PageTables::kernel);
    pages.map(data_address, data, PageTables::kernel);
    m.write64(data, 0x1122'3344'5566'7788u);
    m.hart.satp = pages.satp();
    m.hart.x[s0] = data_address;
    // One PMP entry that lets S-mode reach memory at all.
    m.hart.pmpaddr[0] = ~u64{0} >> 10;
    m.hart.pmpcfg[0] = mym::pmp::a_napot | mym::pmp::r | mym::pmp::w | mym::pmp::x;
    m.enter(mym::privilege::supervisor);

    m.step(); // the first load, which caches the page
    EXPECT_EQ(m.hart.x[a0], 0x1122'3344'5566'7788u);
    // The page is taken out of the tables, with no fence: the hart goes on
    // using what it cached.
    pages.map(data_address, data, 0);
    const std::vector<u8> snapshot = m.machine.snapshot();
    m.step();
    EXPECT_EQ(m.hart.x[a1], 0x1122'3344'5566'7788u);
    EXPECT_EQ(m.hart.mcause, 0u);

    // And so does a machine made from the snapshot.
    for (const MachineConfig& host : policies()) {
        const std::unique_ptr<Machine> restored = Machine::restore(snapshot, host);
        restored->step(0);
        EXPECT_EQ(restored->hart(0).x[a1], 0x1122'3344'5566'7788u);
        EXPECT_EQ(restored->hart(0).mcause, 0u) << "it looked in the page tables";
        EXPECT_EQ(restored->digest(true), m.machine.digest(true));
    }
}

// INT-SNAP-001, IMP-SNAP-003, INT-DEV-002, BEH-DEV-031: the devices are in a snapshot: what
// the guest transmitted and the frontend has not read, what the frontend
// supplied and the guest has not, and the interrupt that waits on it.
TEST(Snapshot, KeepsTheDevices) {
    MachineConfig config = interpreted();
    config.ram_mib = 1;
    config.instructions_per_tick = 1;
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of({
                                   lui(t0, 0x10000), // the UART
                                   li(t1, 'A'),
                                   sb(t1, t0, 0),
                                   li(t1, 'B'),
                                   sb(t1, t0, 0),
                                   li(t1, 1),
                                   sb(t1, t0, 1),   // the received-data interrupt
                                   lui(t2, 0xc000), // the PLIC
                                   sw(t1, t2, 40),  // source 10 has priority 1
                                   lui(28, 0xc002),
                                   li(29, 0x400),
                                   sw(29, 28, 0), // and is enabled for the hart's M-mode
                                   lui(t1, 1),
                                   addi(t1, t1, -2048),
                                   csrw(csr::mie, t1), // the external interrupt ends a wait
                                   wfi,
                                   lbu(s0, t0, 0),
                                   lbu(s1, t0, 0),
                                   spin(),
                               }));
    EXPECT_EQ(machine.run(100).reason, StopReason::idle);
    EXPECT_TRUE(machine.hart(0).waiting);
    u8 taken = 0;
    EXPECT_EQ(machine.uart_read(&taken, 1), 1u);
    EXPECT_EQ(taken, 'A');
    // Input, which raises the UART's interrupt through the PLIC.
    const u8 input[] = {'x', 'y'};
    machine.uart_write(input);
    const std::vector<u8> snapshot = machine.snapshot();

    const std::unique_ptr<Machine> restored = Machine::restore(snapshot, interpreted());
    EXPECT_EQ(restored->digest(true), machine.digest(true));
    u8 output[4] = {};
    EXPECT_EQ(restored->uart_read(output, sizeof(output)), 1u) << "what was read is gone";
    EXPECT_EQ(output[0], 'B');
    EXPECT_EQ(restored->run(100).reason, StopReason::budget_exhausted);
    EXPECT_EQ(restored->read_register(0, s0), 'x');
    EXPECT_EQ(restored->read_register(0, s1), 'y');
    EXPECT_EQ(machine.run(100).reason, StopReason::budget_exhausted);
    EXPECT_EQ(restored->digest(true), machine.digest(true));
}

// INT-SNAP-001, INT-OP-003, BEH-RUN-003: a snapshot holds what the machine
// loads again at a reset, so a machine made from one resets as the original
// does; and one taken after power-off is of a machine that is off.
TEST(Snapshot, KeepsTheImagesAndTheBoot) {
    MachineConfig config = interpreted();
    config.ram_mib = 4;
    Machine machine(config);
    machine.load_kernel(mymtest::greeting_kernel(0x20'0000));
    const u8 initrd[] = {1, 2, 3, 4, 5};
    machine.load_initrd(initrd);
    machine.set_command_line("console=ttyS0");
    const u8 raw[] = {9, 8, 7};
    machine.load_raw(ram_base + 0x1000, raw);
    const u64 fresh = machine.digest(true);
    machine.run(1);

    const std::unique_ptr<Machine> restored = Machine::restore(machine.snapshot(), interpreted());
    EXPECT_TRUE(restored->kernel_boot());
    EXPECT_EQ(restored->digest(true), machine.digest(true));
    EXPECT_EQ(restored->initrd_address(), machine.initrd_address());
    EXPECT_EQ(restored->device_tree_address(), machine.device_tree_address());
    // It has run: nothing more may be loaded (INT-OP-001).
    EXPECT_MYM_ERROR(restored->load_raw(ram_base, raw), ErrorCode::invalid_state);
    restored->reset();
    EXPECT_EQ(restored->digest(true), fresh) << "the images are loaded again";

    const RunResult result = restored->run(1000);
    EXPECT_EQ(result.reason, StopReason::power_off);
    const std::unique_ptr<Machine> off = Machine::restore(restored->snapshot(), interpreted());
    EXPECT_MYM_ERROR(off->run(1), ErrorCode::invalid_state);
    u8 output = 0;
    EXPECT_EQ(off->uart_read(&output, 1), 1u);
    EXPECT_EQ(output, 'K');
    off->reset();
    EXPECT_EQ(off->digest(true), fresh);
}

// INT-SNAP-001, BEH-SBI-007, IMP-THR-008: a snapshot of a machine of several
// harts holds each of them, and which of them are started; nothing one asked
// of another is on its way when it is taken.
TEST(Snapshot, KeepsEveryHart) {
    MachineConfig config = interpreted();
    config.ram_mib = 4;
    config.hart_count = 3;
    config.instructions_per_tick = 1;
    Machine machine(config);
    constexpr u64 code = ram_base + 0x20'0000 + mymtest::kernel_header_size;
    machine.load_kernel(mymtest::kernel_image(
        {
            // Hart 0 starts hart 2 at the loop below, and counts.
            auipc(a1, 0),
            addi(a1, a1, 36),
            li(a0, 2),
            li(a2, 0x77),
            lui(a7, 0x485), // "HSM"
            addi(a7, a7, 0x34d),
            li(a6, 0),
            ecall,
            nop(),
            addi(s0, s0, 1),
            jal(zero, -4),
        },
        0x20'0000));
    machine.run(12); // into the kernel, and through the call
    EXPECT_EQ(machine.hart(2).hsm_state.load(), mym::hsm::started);
    EXPECT_EQ(machine.hart(2).posted.load(), 0u);
    const std::vector<u8> snapshot = machine.snapshot();

    const std::unique_ptr<Machine> restored = Machine::restore(snapshot, interpreted());
    EXPECT_EQ(restored->digest(true), machine.digest(true));
    EXPECT_EQ(restored->hart(1).hsm_state.load(), mym::hsm::stopped);
    EXPECT_EQ(restored->hart(2).hsm_state.load(), mym::hsm::started);
    EXPECT_EQ(restored->read_register(2, a1), 0x77u);
    EXPECT_EQ(restored->read_register(2, mym::reg::pc) & ~u64{0xf}, (code + 36) & ~u64{0xf});
    // The harts do nothing to one another from here, so both machines come
    // to the same state (BEH-DET-004).
    machine.run(500);
    restored->run(500);
    EXPECT_EQ(restored->digest(true), machine.digest(true));
    EXPECT_EQ(restored->hart(1).retired(), 0u);
    EXPECT_GT(restored->read_register(2, s0), 100u);
}

// INT-SNAP-001: what is the frontend's is not in a snapshot: the trace and
// its records, breakpoints, and a stop that was asked for.
TEST(Snapshot, LeavesOutWhatIsTheFrontends) {
    MachineConfig config = interpreted();
    config.ram_mib = 1;
    config.instructions_per_tick = 1;
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of({nop(), nop(), nop(), spin()}));
    machine.set_trace(true);
    machine.run(1);
    machine.add_breakpoint(0, ram_base + 8);
    machine.request_stop();

    const std::unique_ptr<Machine> restored = Machine::restore(machine.snapshot(), interpreted());
    EXPECT_FALSE(restored->trace_enabled());
    u8 record[mym::trace::max_record_size];
    EXPECT_EQ(restored->trace_read(record, sizeof(record)), 0u);
    const RunResult result = restored->run(2);
    EXPECT_EQ(result.reason, StopReason::budget_exhausted);
    EXPECT_EQ(restored->read_register(0, mym::reg::pc), ram_base + 12) << "no breakpoint";
    EXPECT_EQ(machine.run(1).reason, StopReason::stop_requested) << "the original keeps its own";
}

// --- What is refused ---------------------------------------------------------------

/// A snapshot of a small machine that has run a little, with a kernel, an
/// initrd and input waiting: every section has something in it.
std::vector<u8> busy_snapshot() {
    MachineConfig config = interpreted();
    config.ram_mib = 4;
    config.hart_count = 2;
    Machine machine(config);
    machine.load_kernel(mymtest::greeting_kernel(0x20'0000));
    const u8 bytes[] = {1, 2, 3};
    machine.load_initrd(bytes);
    machine.load_raw(ram_base + 0x1000, bytes);
    machine.set_command_line("quiet");
    machine.uart_write(bytes);
    machine.run(1);
    return machine.snapshot();
}

/// Whether restoring `snapshot` is refused as a snapshot must be: with an
/// error of the core's, and nothing else.
bool refused(const std::vector<u8>& snapshot) {
    try {
        Machine::restore(snapshot, interpreted());
    } catch (const mym::Error& error) {
        EXPECT_TRUE(error.code() == ErrorCode::invalid_snapshot ||
                    error.code() == ErrorCode::unsupported)
            << static_cast<int>(error.code());
        return true;
    }
    return false;
}

// INT-SNAP-002: a snapshot says which format it is in and which mym wrote
// it, and one in a format this mym does not read is refused as such.
TEST(Snapshot, RefusesAnotherFormat) {
    std::vector<u8> snapshot = busy_snapshot();
    ASSERT_GE(snapshot.size(), mym::snapshot::header_size);
    EXPECT_TRUE(std::equal(std::begin(mym::snapshot::magic), std::end(mym::snapshot::magic),
                           snapshot.begin()));
    EXPECT_EQ(mym::load_le<u32>(snapshot.data() + 8), mym::snapshot::format_version);
    EXPECT_FALSE(refused(snapshot));

    mym::store_le<u32>(snapshot.data() + 8, mym::snapshot::format_version + 1);
    EXPECT_MYM_ERROR(Machine::restore(snapshot, interpreted()), ErrorCode::unsupported);
    mym::store_le<u32>(snapshot.data() + 8, mym::snapshot::format_version);
    snapshot[0] ^= 0x20;
    EXPECT_MYM_ERROR(Machine::restore(snapshot, interpreted()), ErrorCode::invalid_snapshot);
    EXPECT_MYM_ERROR(Machine::restore({}, interpreted()), ErrorCode::invalid_snapshot);
}

// INT-SNAP-004, IMP-SNAP-001: a snapshot that is cut short, or runs on, is
// refused, wherever the cut falls.
TEST(Snapshot, RefusesASnapshotOfTheWrongLength) {
    const std::vector<u8> snapshot = busy_snapshot();
    for (std::size_t length = 0; length < snapshot.size(); length += length < 64 ? 1 : 251) {
        const std::vector<u8> cut(snapshot.begin(),
                                  snapshot.begin() + static_cast<std::ptrdiff_t>(length));
        EXPECT_TRUE(refused(cut)) << "cut to " << length << " bytes";
    }
    std::vector<u8> longer = snapshot;
    longer.push_back(0);
    EXPECT_TRUE(refused(longer));
}

// INT-SNAP-004, IMP-SNAP-004: a snapshot with anything in it changed is either refused or
// makes a machine, and whatever machine it makes can be run and
// snapshotted. Nothing a snapshot holds is used unchecked.
TEST(Snapshot, SurvivesASnapshotThatWasChanged) {
    const std::vector<u8> snapshot = busy_snapshot();
    // Everything before RAM, which is where the fields are, and a sample of
    // the rest.
    static constexpr u8 ram_tag[] = {'R', 'A', 'M', ' '};
    const auto ram =
        std::search(snapshot.begin(), snapshot.end(), std::begin(ram_tag), std::end(ram_tag));
    const auto fields = static_cast<std::size_t>(ram - snapshot.begin());
    ASSERT_LT(fields, snapshot.size());
    unsigned made = 0;
    unsigned changes = 0;
    for (std::size_t offset = 0; offset < snapshot.size(); offset += offset < fields ? 19 : 4099) {
        for (const u8 change : {u8{0x01}, u8{0xff}}) {
            std::vector<u8> changed = snapshot;
            changed[offset] ^= change;
            ++changes;
            try {
                const std::unique_ptr<Machine> machine = Machine::restore(changed, interpreted());
                ++made;
                machine->step(0);
                machine->step(1);
                machine->snapshot();
            } catch (const mym::Error& error) {
                EXPECT_TRUE(error.code() == ErrorCode::invalid_snapshot ||
                            error.code() == ErrorCode::unsupported ||
                            error.code() == ErrorCode::invalid_state)
                    << "offset " << offset << ": " << static_cast<int>(error.code());
            }
        }
    }
    EXPECT_GT(made, 0u);
    EXPECT_LT(made, changes) << "nothing was ever refused";
}

// INT-SNAP-004, IMP-SNAP-004: fields that hold what no machine's could, or
// that name what the machine does not have.
TEST(Snapshot, RefusesAStateNoMachineCouldBeIn) {
    MachineConfig config = interpreted();
    config.ram_mib = 1;
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of({ld(a0, zero, 0), spin()}));
    machine.hart(0).x[a0] = 0x1234'5678'9abc'def0u;
    machine.hart(0).mtvec = 0x5a5a'5a5a'0000'1000u;
    machine.hart(0).mepc = 0x6b6b'6b6b'0000'2000u;
    const std::vector<u8> snapshot = machine.snapshot();
    const auto with = [&](u64 from, u64 to) {
        std::vector<u8> changed = snapshot;
        u8 pattern[8];
        mym::store_le(pattern, from);
        const auto found =
            std::search(changed.begin(), changed.end(), std::begin(pattern), std::end(pattern));
        EXPECT_NE(found, changed.end());
        if (found != changed.end()) {
            mym::store_le(&*found, to);
        }
        return changed;
    };
    EXPECT_FALSE(refused(with(0x1234'5678'9abc'def0u, 5))) << "a register may hold anything";
    // A CSR may hold only what a write of it can leave there.
    EXPECT_FALSE(refused(with(0x5a5a'5a5a'0000'1000u, 0x5a5a'5a5a'0000'1001u)));
    EXPECT_TRUE(refused(with(0x5a5a'5a5a'0000'1000u, 0x5a5a'5a5a'0000'1002u)))
        << "mtvec in a mode there is not";
    EXPECT_TRUE(refused(with(0x6b6b'6b6b'0000'2000u, 0x6b6b'6b6b'0000'2001u))) << "an odd mepc";

    // The configuration: no harts; RAM beyond what a machine may have.
    std::vector<u8> changed = snapshot;
    const std::size_t configuration =
        mym::snapshot::header_size + mym::snapshot::section_header_size;
    mym::store_le<u32>(changed.data() + configuration, 0);
    EXPECT_TRUE(refused(changed));
    mym::store_le<u32>(changed.data() + configuration, 65);
    EXPECT_TRUE(refused(changed));
    changed = snapshot;
    mym::store_le<u64>(changed.data() + configuration + 8, u64{1} << 40);
    EXPECT_TRUE(refused(changed));
    changed = snapshot;
    mym::store_le<u32>(changed.data() + configuration + 4, 0);
    EXPECT_TRUE(refused(changed)) << "a tick of no instructions";

    // An image that does not fit in RAM.
    EXPECT_TRUE(refused(with(ram_base, ram_base + (u64{1} << 20))));
    EXPECT_TRUE(refused(with(ram_base, 0x1000)));
}

} // namespace
