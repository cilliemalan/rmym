// The machine as a whole: configuration, reset, time, slices and stop reasons.

#include "core/error.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

using namespace rv;
using mym::ErrorCode;
using mym::Machine;
using mym::MachineConfig;
using mym::StopReason;
using mym::u64;
using mym::u8;
using mymtest::load_program;
using mymtest::ram_base;
using mymtest::small_config;
using mymtest::TestMachine;

namespace {

/// Expects `statement` to throw mym::Error with `code`.
#define EXPECT_MYM_ERROR(statement, expected_code)                                                 \
    try {                                                                                          \
        statement;                                                                                 \
        ADD_FAILURE() << "expected an error";                                                      \
    } catch (const mym::Error& error) {                                                            \
        EXPECT_EQ(error.code(), expected_code);                                                    \
    }

MachineConfig config_with_tick(mym::u32 instructions_per_tick) {
    MachineConfig config = small_config();
    config.instructions_per_tick = instructions_per_tick;
    return config;
}

constexpr mym::u32 clint_upper = 0x2000; // lui value for 0x0200_0000
constexpr mym::u32 power_upper = 0x100;  // lui value for 0x0010_0000
constexpr mym::u32 uart_upper = 0x10000; // lui value for 0x1000_0000

/// A program that arms the timer for `tick`, enables its interrupt, and then
/// counts in a1 for ever. Its trap handler, at +0x100, counts interrupts in
/// a2 and pushes the timer `tick` further on.
void load_timer_program(Machine& machine, mym::i64 tick) {
    load_program(machine, {
                              lui(t0, clint_upper + 4), // t0 = mtimecmp
                              li(t1, tick),
                              sd(t1, t0, 0),
                              auipc(t2, 0), // t2 = start of RAM + 12
                              addi(t2, t2, 0x100 - 12),
                              csrw(mym::csr::mtvec, t2),
                              li(t2, 0x80),
                              csrw(mym::csr::mie, t2),            // MTIE
                              csrrsi(zero, mym::csr::mstatus, 8), // MIE
                              addi(a1, a1, 1),                    // loop:
                              jal(zero, -4),
                          });
    load_program(machine,
                 {
                     addi(a2, a2, 1),
                     ld(t1, t0, 0),
                     addi(t1, t1, tick),
                     sd(t1, t0, 0),
                     rv::mret,
                 },
                 ram_base + 0x100);
}

} // namespace

// INT-CFG-002: out-of-range configuration creates nothing.
TEST(Machine, RejectsInvalidConfiguration) {
    MachineConfig config = small_config();
    config.ram_mib = 0;
    EXPECT_MYM_ERROR(Machine{config}, ErrorCode::invalid_argument);
    config.ram_mib = 64 * 1024 + 1;
    EXPECT_MYM_ERROR(Machine{config}, ErrorCode::invalid_argument);

    config = small_config();
    config.hart_count = 0;
    EXPECT_MYM_ERROR(Machine{config}, ErrorCode::invalid_argument);
    config.hart_count = 2; // valid, but milestone 4
    EXPECT_MYM_ERROR(Machine{config}, ErrorCode::unsupported);

    config = small_config();
    config.instructions_per_tick = 0;
    EXPECT_MYM_ERROR(Machine{config}, ErrorCode::invalid_argument);

    config = small_config();
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): deliberate.
    config.tier_policy = static_cast<mym::TierPolicy>(99);
    EXPECT_MYM_ERROR(Machine{config}, ErrorCode::invalid_argument);
}

// INT-CFG-003: with no JIT backend, forcing the JIT fails at creation.
// IMP-JIT-012: and `auto` runs on the interpreter, which is not an error.
TEST(Machine, TierPolicyWithAndWithoutAJit) {
    MachineConfig config = small_config();
    config.tier_policy = mym::TierPolicy::jit_forced;
    if (mym::has_jit()) {
        EXPECT_NE(Machine{config}.jit(), nullptr);
    } else {
        EXPECT_MYM_ERROR(Machine{config}, ErrorCode::unsupported);
    }
    config.tier_policy = mym::TierPolicy::automatic;
    EXPECT_EQ(Machine{config}.jit() != nullptr, mym::has_jit());
    config.tier_policy = mym::TierPolicy::interpreter_only;
    EXPECT_EQ(Machine{config}.jit(), nullptr);
}

// BEH-BOOT-002, BEH-BOOT-004, BEH-MEM-003: the reset state, and RAM that holds
// nothing but the device tree: there is no firmware.
TEST(Machine, ResetState) {
    Machine machine(small_config());
    const mym::Hart& hart = machine.hart(0);
    EXPECT_EQ(hart.pc, ram_base);
    EXPECT_EQ(hart.x[a0], 0u) << "a0 holds the hart id";
    EXPECT_EQ(hart.x[a1], machine.device_tree_address());
    for (unsigned number = 1; number < 32; ++number) {
        if (number != a0 && number != a1) {
            EXPECT_EQ(hart.x[number], 0u) << number;
        }
    }
    EXPECT_EQ(machine.read_csr(0, mym::csr::mstatus) & mym::mstatus::mie, 0u);
    EXPECT_EQ(machine.read_csr(0, mym::csr::mie), 0u);

    u8 magic[4];
    machine.read_memory(machine.device_tree_address(), magic);
    EXPECT_EQ(magic[0], 0xd0);
    EXPECT_EQ(magic[1], 0x0d);
    EXPECT_EQ(magic[2], 0xfe);
    EXPECT_EQ(magic[3], 0xed);

    std::vector<u8> ram(machine.device_tree_address() - ram_base);
    machine.read_memory(ram_base, ram);
    EXPECT_TRUE(std::all_of(ram.begin(), ram.end(), [](u8 byte) { return byte == 0; }));
}

// BEH-MEM-003, IMP-MEM-004: the default size, none of it committed until used.
TEST(Machine, DefaultRamIs256MiB) {
    Machine machine;
    EXPECT_EQ(machine.bus().ram_size(), 256 * mym::platform::mib);
    u8 byte = 1;
    machine.read_memory(ram_base + 200 * mym::platform::mib, {&byte, 1});
    EXPECT_EQ(byte, 0);
}

// BEH-TIME-002, BEH-TIME-003: a slice of T ticks is T x R retired instructions.
TEST(Machine, SliceBudgetIsTicksTimesInstructionsPerTick) {
    TestMachine m({addi(a0, a0, 1), jal(zero, -4)}, config_with_tick(7));
    const mym::RunResult result = m.machine.run(30);
    EXPECT_EQ(result.reason, StopReason::budget_exhausted);
    EXPECT_EQ(result.ticks, 30u);
    EXPECT_EQ(m.hart.retired(), 210u);
    EXPECT_EQ(m.hart.mtime(), 30u);
    EXPECT_EQ(m.machine.run(0).ticks, 0u);
    EXPECT_EQ(m.hart.retired(), 210u);
}

// BEH-TIME-004, BEH-DEV-010: the guest reads mtime as retired instructions / R.
TEST(Machine, GuestReadsTimeFromRetiredInstructions) {
    TestMachine m(
        {
            lui(t0, clint_upper + 0xc), // t0 = 0x0200_c000
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            nop(),
            ld(a0, t0, -8), // mtime at 0x0200_bff8, the 21st instruction
            csrr(a2, mym::csr::time),
            spin(),
        },
        config_with_tick(10));
    m.machine.run(5);
    EXPECT_EQ(m.hart.x[a0], 2u) << "20 instructions had retired";
    EXPECT_EQ(m.hart.x[a2], 2u);
}

// BEH-TIME-004: the timer interrupt arrives at a fixed retired-instruction count.
TEST(Machine, TimerInterruptArrivesAtAFixedInstructionCount) {
    Machine machine(config_with_tick(10));
    load_timer_program(machine, 5);
    const mym::Hart& hart = machine.hart(0);

    machine.run(4);
    EXPECT_EQ(hart.x[a2], 0u);
    while (hart.clock < 50) {
        ASSERT_EQ(hart.mcause, 0u) << "no interrupt before tick 5, at clock " << hart.clock;
        machine.step(0);
    }
    machine.step(0);
    EXPECT_EQ(hart.mcause, mym::cause::interrupt_flag | mym::interrupt::machine_timer);
    EXPECT_EQ(hart.pc, ram_base + 0x100);
}

// IMP-INT-004: the interpreter's loop only compares the clock with a stop
// point, so whatever can make an interrupt deliverable has to end the burst
// there and then. Inside one long slice, the instruction that enables a
// pending interrupt is the last before the trap, and the one that writes
// mtimecmp at a device is too.
TEST(Machine, AnInterruptMadeDeliverableMidSliceIsTakenAtTheNextInstruction) {
    Machine machine(config_with_tick(10));
    load_program(machine, {
                              auipc(t2, 0),
                              addi(t2, t2, 0x100),
                              csrw(mym::csr::mtvec, t2),
                              li(t2, 0x80),
                              csrw(mym::csr::mie, t2), // MTIE; mtimecmp is 0, so it is pending
                              csrrsi(zero, mym::csr::mstatus, 8), // MIE: deliverable from here
                              li(a0, 1),                          // must not run before the trap
                              li(a0, 2),
                              lui(t0, clint_upper + 4),
                              sd(zero, t0, 0), // mtimecmp = 0 again: pending from here
                              li(a0, 3),       // must not run before the second trap
                              spin(),
                          });
    // The handler notes what a0 was, puts the timer out of reach, and returns.
    load_program(machine,
                 {
                     slli(a3, a3, 8),
                     add(a3, a3, a0),
                     addi(a2, a2, 1),
                     lui(t0, clint_upper + 4),
                     li(t1, -1),
                     sd(t1, t0, 0),
                     rv::mret,
                 },
                 ram_base + 0x100);
    EXPECT_EQ(machine.run(100).reason, StopReason::budget_exhausted);
    const mym::Hart& hart = machine.hart(0);
    EXPECT_EQ(hart.x[a2], 2u) << "two interrupts";
    EXPECT_EQ(hart.x[a3], 0x0002u) << "a0 was 0 at the first and 2 at the second";
    EXPECT_EQ(hart.x[a0], 3u);
}

// BEH-DET-002, BEH-DET-003, BEH-TIME-001: the same program reaches the same
// state whatever the slice lengths, and on every run: nothing of the host's
// leaks into guest time.
TEST(Machine, IsDeterministicAcrossSliceLengths) {
    const auto run_in_slices = [](const std::vector<u64>& pattern) {
        Machine machine(config_with_tick(10));
        load_timer_program(machine, 3);
        u64 remaining = 2000;
        for (std::size_t index = 0; remaining != 0; ++index) {
            const u64 ticks = std::min(remaining, pattern[index % pattern.size()]);
            EXPECT_EQ(machine.run(ticks).ticks, ticks);
            remaining -= ticks;
        }
        EXPECT_GT(machine.hart(0).x[a2], 600u) << "the timer interrupt kept firing";
        return machine.digest(true);
    };
    const u64 reference = run_in_slices({2000});
    EXPECT_EQ(run_in_slices({2000}), reference);
    EXPECT_EQ(run_in_slices({1}), reference);
    EXPECT_EQ(run_in_slices({7, 1, 13, 2, 101}), reference);
}

// BEH-DET-002, VER-TIER-001: the digest tells apart machines that differ in
// anything a guest or a frontend can observe, and no others.
TEST(Machine, DigestFollowsTheStateOfTheHartAndOfRam) {
    TestMachine m({li(a0, 5), li(a1, 7), spin()});
    const u64 at_reset = m.machine.digest(true);
    EXPECT_EQ(m.machine.digest(true), at_reset);
    EXPECT_NE(m.machine.digest(false), at_reset) << "RAM holds the program";

    m.step(1);
    const u64 after_one = m.machine.digest(true);
    EXPECT_NE(after_one, at_reset);

    // Each of these is a different state, and going back is the same state.
    const auto differs_while = [&](auto change, auto undo) {
        change();
        const bool differs = m.machine.digest(true) != after_one;
        undo();
        return differs && m.machine.digest(true) == after_one;
    };
    mym::Hart& hart = m.hart;
    EXPECT_TRUE(differs_while([&] { hart.x[a2] = 1; }, [&] { hart.x[a2] = 0; }));
    EXPECT_TRUE(differs_while([&] { hart.f[3] = 1; }, [&] { hart.f[3] = 0; }));
    EXPECT_TRUE(differs_while([&] { hart.pc += 4; }, [&] { hart.pc -= 4; }));
    EXPECT_TRUE(differs_while([&] { hart.mscratch = 9; }, [&] { hart.mscratch = 0; }));
    EXPECT_TRUE(differs_while([&] { hart.mtimecmp = 9; }, [&] { hart.mtimecmp = 0; }));
    EXPECT_TRUE(differs_while([&] { hart.fflags = 1; }, [&] { hart.fflags = 0; }));

    // RAM: a byte anywhere counts, and zeroes written where nothing ever was
    // do not, since unused RAM is zeroes.
    const u64 far = ram_base + m.machine.bus().ram_size() / 2;
    const u8 marked[] = {1};
    const u8 cleared[] = {0};
    EXPECT_TRUE(differs_while([&] { m.machine.write_memory(far, marked); },
                              [&] { m.machine.write_memory(far, cleared); }));
}

// BEH-TIME-005: WFI consumes time without retiring instructions, up to the
// timer deadline.
TEST(Machine, WaitJumpsToTheTimerDeadline) {
    Machine machine(config_with_tick(10));
    load_program(machine, {
                              lui(t0, clint_upper + 4),
                              li(t1, 500),
                              sd(t1, t0, 0), // mtimecmp = 500
                              li(t2, 0x80),
                              csrw(mym::csr::mie, t2), // MTIE, with interrupts globally off
                              rv::wfi,
                              csrr(a0, mym::csr::time), // resumes here when the timer is pending
                              spin(),
                          });
    const mym::Hart& hart = machine.hart(0);
    const mym::RunResult result = machine.run(600);
    EXPECT_EQ(result.reason, StopReason::budget_exhausted);
    EXPECT_EQ(result.ticks, 600u);
    EXPECT_EQ(hart.x[a0], 500u) << "woke exactly at the deadline";
    EXPECT_EQ(hart.mtime(), 600u);
    EXPECT_LT(hart.retired(), 1100u);
}

// BEH-RUN-001, BEH-TIME-005: waiting with no timer set is idle, and the
// slice's time still passes.
TEST(Machine, WaitingWithNoDeadlineIsIdle) {
    TestMachine m({rv::wfi, li(a0, 1), spin()});
    mym::RunResult result = m.machine.run(100);
    EXPECT_EQ(result.reason, StopReason::idle);
    EXPECT_EQ(result.ticks, 100u);
    EXPECT_EQ(m.hart.retired(), 1u);
    result = m.machine.run(100);
    EXPECT_EQ(result.reason, StopReason::idle);
    EXPECT_EQ(m.hart.mtime(), 200u);
    EXPECT_EQ(m.hart.x[a0], 0u);
}

TEST(Machine, WaitEndsWhenAnInterruptIsPendingEvenIfDisabledGlobally) {
    TestMachine m({li(t2, 0x80), csrw(mym::csr::mie, t2), rv::wfi, li(a0, 1), spin()});
    // mtimecmp is 0 at reset, so the timer interrupt is already pending.
    m.machine.run(1);
    EXPECT_EQ(m.hart.x[a0], 1u);
}

// BEH-DEV-001, BEH-RUN-001, BEH-RUN-003.
TEST(Machine, PowerOffReportsTheExitCodeAndIsFinal) {
    TestMachine m({
        lui(t0, power_upper),
        lui(t1, 0x2a3),      // 0x002a_3000
        addi(t1, t1, 0x333), // 0x002a_3333: fail with code 42
        sw(t1, t0, 0),
        li(a0, 1), // must not run
        spin(),
    });
    const mym::RunResult result = m.machine.run(100);
    EXPECT_EQ(result.reason, StopReason::power_off);
    EXPECT_EQ(result.exit_code, 42u);
    EXPECT_EQ(result.ticks, 0u) << "BEH-RUN-002: the unused time did not pass";
    EXPECT_EQ(m.hart.x[a0], 0u);
    EXPECT_EQ(m.hart.pc, ram_base + 16) << "stopped at an instruction boundary";
    EXPECT_MYM_ERROR(m.machine.run(1), ErrorCode::invalid_state);
    EXPECT_MYM_ERROR(m.machine.step(0), ErrorCode::invalid_state);

    m.machine.reset();
    EXPECT_EQ(m.machine.run(100).reason, StopReason::power_off) << "runs again after a reset";
}

TEST(Machine, PowerOffWithThePassCommandHasCodeZero) {
    TestMachine m({lui(t0, power_upper), lui(t1, 5), addi(t1, t1, 0x555), sw(t1, t0, 0), spin()});
    const mym::RunResult result = m.machine.run(10);
    EXPECT_EQ(result.reason, StopReason::power_off);
    EXPECT_EQ(result.exit_code, 0u);
}

// BEH-RUN-003: after a guest reset the machine is in its reset state with its
// images reloaded.
TEST(Machine, GuestResetReloadsImages) {
    TestMachine m({
        lui(t0, power_upper),
        lui(t1, 7),
        addi(t1, t1, 0x777),    // 0x7777
        auipc(a2, 0),           // a2 = start of RAM + 12
        sd(t1, a2, 0x100 - 12), // scribble on RAM
        sd(zero, a2, 4 - 12),   // and on the program itself
        sw(t1, t0, 0),
        spin(),
    });
    const u64 original = m.read64(ram_base + 4);
    const mym::RunResult result = m.machine.run(100);
    EXPECT_EQ(result.reason, StopReason::reset);
    EXPECT_EQ(m.hart.pc, ram_base);
    EXPECT_EQ(m.hart.x[t1], 0u);
    EXPECT_EQ(m.hart.retired(), 0u);
    EXPECT_EQ(m.hart.mtime(), 0u);
    EXPECT_EQ(m.read64(ram_base + 0x100), 0u);
    EXPECT_EQ(m.read64(ram_base + 4), original);
    EXPECT_EQ(m.machine.run(100).reason, StopReason::reset) << "and it runs again";
}

// INT-RUN-002, BEH-RUN-002.
TEST(Machine, StopRequestedBeforeASliceAppliesToIt) {
    TestMachine m({addi(a0, a0, 1), jal(zero, -4)});
    m.machine.request_stop();
    mym::RunResult result = m.machine.run(100);
    EXPECT_EQ(result.reason, StopReason::stop_requested);
    EXPECT_EQ(result.ticks, 0u);
    EXPECT_EQ(m.hart.retired(), 0u);
    result = m.machine.run(100);
    EXPECT_EQ(result.reason, StopReason::budget_exhausted) << "the request was used up";
    EXPECT_EQ(result.ticks, 100u);
}

// INT-RUN-002, IMP-THR-003, BEH-SEC-002: a stop from another thread ends a
// slice that would otherwise run for a very long time.
TEST(Machine, StopRequestedFromAnotherThreadEndsTheSlice) {
    TestMachine m({addi(a0, a0, 1), jal(zero, -4)});
    std::thread stopper([&m] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        m.machine.request_stop();
    });
    constexpr u64 forever = u64{1} << 50;
    const mym::RunResult result = m.machine.run(forever);
    stopper.join();
    EXPECT_EQ(result.reason, StopReason::stop_requested);
    EXPECT_LT(result.ticks, forever);
    EXPECT_EQ(m.hart.clock, m.hart.retired()) << "stopped at an instruction boundary";
    EXPECT_EQ(m.hart.x[a0], (m.hart.retired() + 1) / 2);
}

// BEH-SEC-002, BEH-TIME-008: a guest that traps without ever retiring an
// instruction still uses up its slice.
TEST(Machine, TrapStormStillEndsTheSlice) {
    Machine machine(small_config()); // empty RAM: the first instruction is illegal
    mym::Hart& hart = machine.hart(0);
    hart.mtvec = 0x10; // and the handler cannot be fetched
    const mym::RunResult result = machine.run(50);
    EXPECT_EQ(result.reason, StopReason::budget_exhausted);
    EXPECT_EQ(result.ticks, 50u);
    EXPECT_EQ(hart.retired(), 0u);
}

TEST(Machine, RejectsASliceTooLongToCount) {
    TestMachine m({spin()});
    EXPECT_MYM_ERROR(m.machine.run(~u64{0}), ErrorCode::invalid_argument);
    EXPECT_EQ(m.hart.clock, 0u);
}

// INT-DBG-002, INT-DBG-008: breakpoints stop a slice before the instruction,
// without the guest being able to tell.
TEST(Machine, BreakpointsStopBeforeTheInstruction) {
    TestMachine m({addi(a0, a0, 1), addi(a0, a0, 1), addi(a0, a0, 1), jal(zero, -12)});
    const u64 before = m.read64(ram_base);
    m.machine.add_breakpoint(0, ram_base + 8);
    m.machine.add_breakpoint(0, ram_base + 8); // adding twice is harmless

    mym::RunResult result = m.machine.run(100);
    EXPECT_EQ(result.reason, StopReason::breakpoint);
    EXPECT_EQ(result.hart, 0u);
    EXPECT_EQ(m.hart.pc, ram_base + 8);
    EXPECT_EQ(m.hart.x[a0], 2u);
    EXPECT_EQ(m.read64(ram_base), before) << "guest memory is untouched";

    result = m.machine.run(100); // gets past it, and comes round again
    EXPECT_EQ(result.reason, StopReason::breakpoint);
    EXPECT_EQ(m.hart.x[a0], 5u);

    m.machine.remove_breakpoint(0, ram_base + 8);
    EXPECT_MYM_ERROR(m.machine.remove_breakpoint(0, ram_base + 8), ErrorCode::invalid_argument);
    EXPECT_EQ(m.machine.run(1).reason, StopReason::budget_exhausted);
}

// INT-DBG-005 in spirit: watching for breakpoints does not change what the
// guest does.
TEST(Machine, BreakpointsDoNotChangeExecution) {
    const auto run = [](bool with_breakpoint) {
        Machine machine(config_with_tick(10));
        load_timer_program(machine, 3);
        if (with_breakpoint) {
            machine.add_breakpoint(0, ram_base + 0x800); // never reached
        }
        machine.run(500);
        return machine.digest(true);
    };
    EXPECT_EQ(run(true), run(false));
}

// INT-DBG-008.
TEST(Machine, StepRunsOneInstruction) {
    TestMachine m({addi(a0, a0, 1), addi(a0, a0, 1)});
    const mym::RunResult result = m.machine.step(0);
    EXPECT_EQ(result.reason, StopReason::breakpoint);
    EXPECT_EQ(m.hart.x[a0], 1u);
    EXPECT_EQ(m.hart.pc, ram_base + 4);
    EXPECT_MYM_ERROR(m.machine.step(1), ErrorCode::invalid_argument);
}

// BEH-BOOT-001, BEH-BOOT-003, INT-OP-001, INT-OP-002, INT-OP-003.
TEST(Machine, LoadsRawImagesOnlyBeforeRunningAndOnlyIntoRam) {
    Machine machine(small_config());
    const std::vector<u8> bytes = {1, 2, 3, 4};
    machine.load_raw(ram_base + 0x10, bytes);
    u8 read[4];
    machine.read_memory(ram_base + 0x10, read);
    EXPECT_EQ(read[3], 4);

    EXPECT_MYM_ERROR(machine.load_raw(0x1000, bytes), ErrorCode::invalid_image);
    EXPECT_MYM_ERROR(machine.load_raw(ram_base + mym::platform::mib - 2, bytes),
                     ErrorCode::invalid_image);
    // Images may not overwrite the device tree.
    EXPECT_MYM_ERROR(machine.load_raw(machine.device_tree_address() - 2, bytes),
                     ErrorCode::invalid_image);
    EXPECT_MYM_ERROR(machine.load_raw(~u64{0} - 1, bytes), ErrorCode::invalid_image);

    machine.set_entry(ram_base + 0x10);
    EXPECT_EQ(machine.hart(0).pc, ram_base + 0x10);

    machine.run(1);
    EXPECT_MYM_ERROR(machine.load_raw(ram_base, bytes), ErrorCode::invalid_state);
    EXPECT_MYM_ERROR(machine.set_entry(ram_base), ErrorCode::invalid_state);

    machine.reset();
    machine.read_memory(ram_base + 0x10, read);
    EXPECT_EQ(read[0], 1) << "images are reloaded";
    EXPECT_EQ(machine.hart(0).pc, ram_base + 0x10) << "and the entry point is kept";
    EXPECT_NO_THROW(machine.load_raw(ram_base, bytes)) << "loading is allowed again";
}

// BEH-DEV-030, BEH-DEV-031, BEH-TIME-006, INT-DEV-001, INT-DEV-002: input is
// supplied, and output collected, between slices.
TEST(Machine, UartCarriesBytesBothWays) {
    TestMachine m({
        lui(t0, uart_upper),
        lbu(t1, t0, 5), // loop: line status
        addi(t2, zero, 1),
        op(0, 7, t1, t1, t2), // and with data-ready
        beq(t1, zero, -12),
        lbu(a0, t0, 0), // receive
        addi(a0, a0, 1),
        sb(a0, t0, 0), // transmit the byte plus one
        jal(zero, -28),
    });
    const u8 input[] = {'a', 'b', 'c'};
    m.machine.uart_write(input);
    m.machine.run(10);
    m.machine.run(10); // output accumulates across slices until it is taken

    u8 output[2] = {};
    EXPECT_EQ(m.machine.uart_read(output, 2), 2u);
    EXPECT_EQ(output[0], 'b');
    EXPECT_EQ(output[1], 'c');
    EXPECT_EQ(m.machine.uart_read(output, 2), 1u);
    EXPECT_EQ(output[0], 'd');
    EXPECT_EQ(m.machine.uart_read(output, 2), 0u);
}

// INT-DBG-001, INT-DBG-003, INT-DBG-007: registers, CSRs and RAM between slices.
TEST(Machine, InspectsAndChangesState) {
    Machine machine(small_config());
    machine.write_register(0, mym::reg::x0 + 5, 55);
    machine.write_register(0, mym::reg::x0, 55);
    machine.write_register(0, mym::reg::f0 + 31, 66);
    machine.write_register(0, mym::reg::pc, ram_base + 0x101);
    EXPECT_EQ(machine.read_register(0, 5), 55u);
    EXPECT_EQ(machine.read_register(0, 0), 0u) << "x0 stays zero";
    EXPECT_EQ(machine.read_register(0, 63), 66u);
    EXPECT_EQ(machine.read_register(0, mym::reg::pc), ram_base + 0x100);
    EXPECT_MYM_ERROR(machine.read_register(0, 65), ErrorCode::invalid_argument);
    EXPECT_MYM_ERROR(machine.write_register(0, 65, 0), ErrorCode::invalid_argument);
    EXPECT_MYM_ERROR(machine.read_register(1, 0), ErrorCode::invalid_argument);

    EXPECT_MYM_ERROR(machine.read_csr(0, 0x181), ErrorCode::invalid_argument); // no such CSR
    EXPECT_MYM_ERROR(machine.read_csr(0, 0x1000), ErrorCode::invalid_argument);
    EXPECT_MYM_ERROR(machine.write_csr(0, mym::csr::mhartid, 1), ErrorCode::invalid_argument);

    u8 byte = 0;
    EXPECT_MYM_ERROR(machine.read_memory(mym::platform::uart_base, {&byte, 1}),
                     ErrorCode::invalid_argument);
    EXPECT_MYM_ERROR(machine.write_memory(ram_base - 1, {&byte, 1}), ErrorCode::invalid_argument);
    EXPECT_MYM_ERROR(machine.read_memory(ram_base + mym::platform::mib, {&byte, 1}),
                     ErrorCode::invalid_argument);
}
