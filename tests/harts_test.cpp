// Machines of several harts: harts on parallel threads, what they do to one
// another through memory, the CLINT and the SBI, and how a slice of them
// starts, sleeps and stops (BEH-ATOM, BEH-TIME, BEH-SBI-008 to 010, IMP-THR).
//
// Under the thread sanitizer these check mym's own state. The guests here
// share memory only through atomic instructions, which are host atomics, so
// that what the sanitizer reports is never the guest's own race.

#include "core/error.hpp"
#include "core/jit/jit.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>
#include <vector>

using namespace rv;
using mym::Hart;
using mym::i64;
using mym::Machine;
using mym::MachineConfig;
using mym::RunResult;
using mym::StopReason;
using mym::TierPolicy;
using mym::u32;
using mym::u64;
using mym::u8;
using mymtest::bytes_of;
using mymtest::ram_base;

namespace {

namespace csr = mym::csr;

#if defined(__SANITIZE_THREAD__)
constexpr bool thread_sanitizer = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
constexpr bool thread_sanitizer = true;
#else
constexpr bool thread_sanitizer = false;
#endif
#else
constexpr bool thread_sanitizer = false;
#endif

// Registers the helpers have no name for.
constexpr u32 t3 = 28;
constexpr u32 t4 = 29;

// The atomic instructions on doublewords, by their funct5.
constexpr u32 amoadd_d(u32 rd, u32 address, u32 source) noexcept {
    return amo(0, 3, rd, address, source);
}
constexpr u32 lr_d(u32 rd, u32 address) noexcept {
    return amo(2, 3, rd, address, zero);
}
constexpr u32 sc_d(u32 rd, u32 address, u32 source) noexcept {
    return amo(3, 3, rd, address, source);
}

/// A machine of `harts` harts in which a tick is an instruction.
MachineConfig harts_config(u32 harts, TierPolicy policy = TierPolicy::interpreter_only) {
    MachineConfig config = mymtest::small_config();
    config.hart_count = harts;
    config.instructions_per_tick = 1;
    config.tier_policy = policy;
    return config;
}

/// The same machine under each tier policy this build can run.
std::vector<MachineConfig> policies(u32 harts, u32 cache_kib = 256) {
    std::vector<MachineConfig> all{harts_config(harts)};
    if (mym::has_jit()) {
        MachineConfig config = harts_config(harts, TierPolicy::jit_forced);
        config.jit_cache_kib = cache_kib;
        all.push_back(config);
        config.tier_policy = TierPolicy::automatic;
        config.jit_threshold = 1;
        config.jit_threads = 1;
        all.push_back(config);
    }
    return all;
}

/// Runs slices until one ends for `wanted`, and returns its result; or the
/// last result, if none does within `slices`.
RunResult run_until(Machine& machine, StopReason wanted, int slices = 400, u64 ticks = 5000) {
    RunResult result;
    for (int slice = 0; slice < slices; ++slice) {
        result = machine.run(ticks);
        if (result.reason == wanted) {
            break;
        }
    }
    return result;
}

u64 read64(Machine& machine, u64 address) {
    u8 bytes[8];
    machine.read_memory(address, bytes);
    return mym::load_le<u64>(bytes);
}

// --- Creation and reset ---------------------------------------------------------

// BEH-BOOT-002, INT-CFG-002: every hart starts at the entry point in M-mode
// with its own id in a0 and the device tree in a1.
TEST(Harts, EachStartsAtTheEntryPointWithItsId) {
    Machine machine(harts_config(4));
    machine.load_raw(ram_base + 0x100, bytes_of({spin()}));
    machine.set_entry(ram_base + 0x100);
    for (u32 hart = 0; hart < 4; ++hart) {
        EXPECT_EQ(machine.read_register(hart, mym::reg::pc), ram_base + 0x100);
        EXPECT_EQ(machine.read_register(hart, a0), hart);
        EXPECT_EQ(machine.read_register(hart, a1), machine.device_tree_address());
        EXPECT_EQ(machine.hart(hart).privilege, mym::privilege::machine);
        EXPECT_EQ(machine.read_csr(hart, csr::mhartid), hart);
    }
    EXPECT_THROW(machine.read_register(4, a0), mym::Error);
}

// BEH-TIME-003, IMP-THR-001, IMP-THR-002: every hart receives the slice's
// budget and runs through it on a thread of its own, and the slice ends
// when each has used it.
TEST(Harts, EachReceivesTheBudgetOfTheSlice) {
    for (const MachineConfig& config : policies(3)) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({addi(s0, s0, 1), jal(zero, -4)}));
        RunResult result = machine.run(1000);
        EXPECT_EQ(result.reason, StopReason::budget_exhausted);
        EXPECT_EQ(result.ticks, 1000u);
        for (u32 hart = 0; hart < 3; ++hart) {
            EXPECT_EQ(machine.hart(hart).clock, 1000u);
            EXPECT_EQ(machine.read_register(hart, s0), 500u);
        }
        result = machine.run(7);
        EXPECT_EQ(result.ticks, 7u);
        for (u32 hart = 0; hart < 3; ++hart) {
            EXPECT_EQ(machine.hart(hart).clock, 1007u);
        }
    }
}

// --- Atomics ----------------------------------------------------------------------

// BEH-ATOM-001, IMP-JIT-014, IMP-THR-006: an AMO is atomic with respect to
// every other hart: no increment is lost, whichever tier runs it.
TEST(Harts, AmoIsAtomicBetweenHarts) {
    for (const MachineConfig& config : policies(4)) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({
                                       auipc(t0, 1), // the counter, a page on
                                       li(t1, 1),
                                       lui(t2, 2), // 8192 times
                                       amoadd_d(zero, t0, t1),
                                       addi(t2, t2, -1),
                                       bne(t2, zero, -8),
                                       wfi,
                                       jal(zero, -4),
                                   }));
        const RunResult result = run_until(machine, StopReason::idle);
        EXPECT_EQ(result.reason, StopReason::idle);
        EXPECT_EQ(read64(machine, ram_base + 0x1000), 4u * 8192u)
            << "tier policy " << static_cast<u32>(config.tier_policy);
    }
}

// BEH-ATOM-002: a store-conditional succeeds only if memory still holds what
// the load-reserved read, and stores atomically with that comparison.
TEST(Harts, StoreConditionalIsAtomicBetweenHarts) {
    for (const MachineConfig& config : policies(4)) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({
                                       auipc(t0, 1),
                                       lui(t2, 1), // 4096 times
                                       lr_d(t3, t0),
                                       addi(t3, t3, 1),
                                       sc_d(t4, t0, t3),
                                       bne(t4, zero, -12), // again, if it failed
                                       addi(t2, t2, -1),
                                       bne(t2, zero, -20),
                                       wfi,
                                       jal(zero, -4),
                                   }));
        const RunResult result = run_until(machine, StopReason::idle);
        EXPECT_EQ(result.reason, StopReason::idle);
        EXPECT_EQ(read64(machine, ram_base + 0x1000), 4u * 4096u)
            << "tier policy " << static_cast<u32>(config.tier_policy);
    }
}

// --- Interrupts between harts, and waiting ----------------------------------------

/// Hart 0 raises hart 1's software interrupt through the CLINT and waits for
/// ever. Hart 1 waits for the interrupt, and powers the machine off with
/// code 7 when it takes it.
void load_interrupt_program(Machine& machine) {
    machine.load_raw(ram_base, bytes_of({
                                   bne(a0, zero, 24),
                                   // Hart 0.
                                   lui(t0, 0x2000), // the CLINT
                                   li(t1, 1),
                                   sw(t1, t0, 4), // msip of hart 1
                                   wfi,
                                   jal(zero, -4),
                                   // Hart 1.
                                   auipc(t0, 0),
                                   addi(t0, t0, 32),
                                   csrw(csr::mtvec, t0),
                                   li(t1, 8), // the machine software interrupt
                                   csrw(csr::mie, t1),
                                   csrrsi(zero, csr::mstatus, 8),
                                   wfi,
                                   jal(zero, -4),
                                   // Hart 1's handler.
                                   lui(t0, 0x100), // the power device
                                   lui(t1, 0x73),
                                   addi(t1, t1, 0x333), // power off, code 7
                                   sw(t1, t0, 0),
                                   spin(),
                               }));
}

// BEH-TIME-007, BEH-DEV-010, IMP-THR-005: a software interrupt one hart
// raises for another reaches it, and wakes it if it waits. BEH-RUN-001,
// IMP-THR-003: the power-off of one hart ends the slice for all, and the
// result names the hart.
TEST(Harts, OneHartInterruptsAnotherThroughTheClint) {
    for (const MachineConfig& config : policies(2)) {
        Machine machine(config);
        load_interrupt_program(machine);
        const RunResult result = run_until(machine, StopReason::power_off, 10);
        EXPECT_EQ(result.reason, StopReason::power_off);
        EXPECT_EQ(result.exit_code, 7u);
        EXPECT_EQ(result.hart, 1u);
        EXPECT_EQ(machine.hart(1).mcause, mym::cause::interrupt_flag | 3);
        EXPECT_THROW(machine.run(1), mym::Error) << "BEH-RUN-003";
    }
}

// BEH-RUN-001: a slice in which every hart waits, with no timer to wake any,
// ends idle, and has advanced time by its whole length all the same.
TEST(Harts, ASliceOfWaitingHartsIsIdle) {
    Machine machine(harts_config(3));
    machine.load_raw(ram_base, bytes_of({wfi, jal(zero, -4)}));
    RunResult result = machine.run(1000);
    EXPECT_EQ(result.reason, StopReason::idle);
    EXPECT_EQ(result.ticks, 1000u);
    for (u32 hart = 0; hart < 3; ++hart) {
        EXPECT_EQ(machine.hart(hart).clock, 1000u);
        EXPECT_TRUE(machine.hart(hart).waiting);
    }
    // One hart that runs is enough for it not to be.
    machine.reset();
    machine.load_raw(ram_base, bytes_of({bne(a0, zero, 8), spin(), wfi, jal(zero, -4)}));
    result = machine.run(1000);
    EXPECT_EQ(result.reason, StopReason::budget_exhausted);
    EXPECT_EQ(machine.hart(1).clock, 1000u);
}

// BEH-TIME-004, BEH-TIME-005, IMP-THR-009: a hart's timer interrupt becomes
// pending at a fixed count of its own clock, whatever the other harts do
// meanwhile, and a hart that waits for it has its time jump there, once the
// hart that runs has come that far.
TEST(Harts, AWaitingHartWakesAtItsOwnTimerDeadline) {
    u64 reference = 0;
    for (const MachineConfig& config : policies(2)) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({
                                       bne(a0, zero, 8),
                                       spin(), // hart 0 runs
                                       // Hart 1.
                                       auipc(t0, 0),
                                       addi(t0, t0, 40),
                                       csrw(csr::mtvec, t0),
                                       lui(t0, 0x2004), // the timer comparators
                                       li(t1, 500),
                                       sd(t1, t0, 8), // hart 1's
                                       li(t1, 0x80),  // the machine timer interrupt
                                       csrw(csr::mie, t1),
                                       csrrsi(zero, csr::mstatus, 8),
                                       wfi,
                                       // Its handler: what time is it?
                                       lui(t0, 0x200c),
                                       ld(s0, t0, -8), // mtime
                                       spin(),
                                   }));
        const RunResult result = machine.run(1000);
        EXPECT_EQ(result.reason, StopReason::budget_exhausted);
        EXPECT_EQ(machine.hart(1).mcause, mym::cause::interrupt_flag | 7);
        const u64 woke = machine.read_register(1, s0);
        EXPECT_GE(woke, 500u);
        EXPECT_LE(woke, 504u);
        EXPECT_EQ(machine.hart(0).clock, 1000u);
        EXPECT_EQ(machine.hart(1).clock, 1000u);
        // BEH-DET-004: the same in every tier.
        const u64 digest = machine.digest(true);
        if (reference == 0) {
            reference = digest;
        }
        EXPECT_EQ(digest, reference) << "tier policy " << static_cast<u32>(config.tier_policy);
    }
}

// BEH-TIME-005, BEH-TIME-007, IMP-THR-009: a hart that waits with no timer
// of its own follows the clocks of the harts that run, so that an interrupt
// one of them raises ends its wait at about the time it was raised.
TEST(Harts, AWaitingHartFollowsTheClockOfTheOthers) {
    for (const MachineConfig& config : policies(2)) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({
                                       bne(a0, zero, 32),
                                       // Hart 0: after 4000 instructions, interrupt hart 1.
                                       lui(t2, 1),
                                       addi(t2, t2, -2048), // 2048 times round
                                       addi(t2, t2, -1),
                                       bne(t2, zero, -4),
                                       lui(t0, 0x2000),
                                       sw(a1, t0, 4), // a1 is odd: the device tree is not
                                       spin(),
                                       // Hart 1: wait for it.
                                       auipc(t0, 0),
                                       addi(t0, t0, 28),
                                       csrw(csr::mtvec, t0),
                                       li(t1, 8),
                                       csrw(csr::mie, t1),
                                       csrrsi(zero, csr::mstatus, 8),
                                       wfi,
                                       // Its handler: what time is it?
                                       lui(t0, 0x200c),
                                       ld(s0, t0, -8),
                                       spin(),
                                   }));
        machine.hart(0).x[a1] = 1;
        const RunResult result = machine.run(100'000);
        EXPECT_EQ(result.reason, StopReason::budget_exhausted);
        EXPECT_EQ(machine.hart(1).mcause, mym::cause::interrupt_flag | 3);
        // Unless hart 0 was the quicker, and the interrupt was pending
        // before hart 1 ever waited: then hart 1 took it at its own time.
        const u64 woke = machine.read_register(1, s0);
        if (woke > 16) {
            EXPECT_GE(woke, 4000u) << "tier policy " << static_cast<u32>(config.tier_policy);
            EXPECT_LE(woke, 4200u) << "tier policy " << static_cast<u32>(config.tier_policy);
        }
    }
}

// IMP-THR-004, IMP-THR-006, IMP-MEM-005: what the frontend supplies reaches
// the devices between slices, and a device serves several harts at once: of
// two harts that both read the UART, one receives each byte.
TEST(Harts, HartsShareTheUart) {
    for (const MachineConfig& config : policies(2)) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({
                                       lui(t0, 0x10000), // the UART
                                       lbu(t1, t0, 5),   // line status
                                       op_imm(1, 7, t1, t1),
                                       beq(t1, zero, -8), // nothing received yet
                                       lbu(s0, t0, 0),
                                       spin(),
                                   }));
        machine.run(100);
        const u8 byte = 'x';
        machine.uart_write({&byte, 1});
        machine.run(100'000);
        const u64 first = machine.read_register(0, s0);
        const u64 second = machine.read_register(1, s0);
        EXPECT_TRUE((first == 'x' && second == 0) || (first == 0 && second == 'x'))
            << first << " " << second;
    }
}

// --- Stopping -----------------------------------------------------------------------

// INT-RUN-002, IMP-THR-003: a stop request ends the slice for every hart,
// and one made while no slice runs ends the next.
TEST(Harts, AStopRequestStopsEveryHart) {
    for (const MachineConfig& config : policies(3)) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({addi(s0, s0, 1), jal(zero, -4)}));
        machine.request_stop();
        RunResult result = machine.run(1000);
        EXPECT_EQ(result.reason, StopReason::stop_requested);
        EXPECT_EQ(result.ticks, 0u) << "BEH-RUN-002";
        result = machine.run(1000);
        EXPECT_EQ(result.reason, StopReason::budget_exhausted);

        std::thread stopper([&machine] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            machine.request_stop();
        });
        result = machine.run(u64{1} << 40);
        stopper.join();
        EXPECT_EQ(result.reason, StopReason::stop_requested);
        // BEH-RUN-002: the harts stopped wherever they were; the next slice
        // brings them together again.
        result = machine.run(10);
        EXPECT_EQ(result.reason, StopReason::budget_exhausted);
        EXPECT_EQ(machine.hart(0).clock, machine.hart(1).clock);
        EXPECT_EQ(machine.hart(1).clock, machine.hart(2).clock);
    }
}

// INT-DBG-008: a breakpoint is of one hart: the slice stops when that hart
// reaches it, and names it; the others pass the address by.
TEST(Harts, ABreakpointStopsTheSliceForItsHart) {
    Machine machine(harts_config(2));
    machine.load_raw(ram_base, bytes_of({nop(), nop(), nop(), spin()}));
    machine.add_breakpoint(1, ram_base + 8);
    RunResult result = machine.run(1000);
    EXPECT_EQ(result.reason, StopReason::breakpoint);
    EXPECT_EQ(result.hart, 1u);
    EXPECT_EQ(machine.read_register(1, mym::reg::pc), ram_base + 8);
    EXPECT_THROW(machine.remove_breakpoint(0, ram_base + 8), mym::Error);
    machine.remove_breakpoint(1, ram_base + 8);
    result = machine.run(1000);
    EXPECT_EQ(result.reason, StopReason::budget_exhausted);
    EXPECT_EQ(machine.read_register(0, mym::reg::pc), ram_base + 12);
    EXPECT_EQ(machine.read_register(1, mym::reg::pc), ram_base + 12);
    EXPECT_EQ(machine.hart(0).clock, machine.hart(1).clock);
}

// INT-DBG-008: a step runs one hart, and no other.
TEST(Harts, AStepRunsOneHart) {
    Machine machine(harts_config(2));
    machine.load_raw(ram_base, bytes_of({nop(), nop(), nop(), spin()}));
    const RunResult result = machine.step(1);
    EXPECT_EQ(result.reason, StopReason::breakpoint);
    EXPECT_EQ(result.hart, 1u);
    EXPECT_EQ(machine.read_register(1, mym::reg::pc), ram_base + 4);
    EXPECT_EQ(machine.read_register(0, mym::reg::pc), ram_base);
    EXPECT_EQ(machine.hart(0).clock, 0u);
}

// INT-DBG-004: the trace of a machine of several harts says which hart each
// record is of.
TEST(Harts, TheTraceNamesTheHart) {
    Machine machine(harts_config(2));
    machine.load_raw(ram_base, bytes_of({addi(s0, s0, 1), jal(zero, -4)}));
    machine.set_trace(true);
    machine.run(8);
    std::vector<u8> records(std::size_t{1} << 16);
    const std::size_t size = machine.trace_read(records.data(), records.size());
    u32 seen[2] = {0, 0};
    for (std::size_t offset = 0; offset < size;) {
        const u32 hart = mym::load_le<mym::u16>(records.data() + offset + 6);
        if (hart >= 2) {
            FAIL() << "a record of hart " << hart;
        }
        ++seen[hart];
        offset += mym::load_le<u32>(records.data() + offset);
    }
    EXPECT_EQ(seen[0], 8u);
    EXPECT_EQ(seen[1], 8u);
}

// --- The tiers --------------------------------------------------------------------

/// Runs a machine of every tier policy in slices, and expects the same state
/// digest, RAM included, at every slice boundary (VER-TIER-001).
void expect_tiers_agree(u32 harts, const std::vector<u32>& program, u64 total, u32 cache_kib,
                        bool expect_discards) {
    constexpr u64 slices[] = {397, 1, 601, 3, 2048};
    std::vector<u64> reference;
    for (const MachineConfig& config : policies(harts, cache_kib)) {
        Machine machine(config);
        std::vector<u8> bytes;
        for (const u32 word : program) {
            for (unsigned shift = 0; shift < 32; shift += 8) {
                bytes.push_back(static_cast<u8>(word >> shift));
            }
        }
        machine.load_raw(ram_base, bytes);
        std::vector<u64> digests;
        u64 done = 0;
        for (std::size_t index = 0; done < total; ++index) {
            const u64 slice = std::min(slices[index % std::size(slices)], total - done);
            machine.run(slice);
            done += slice;
            digests.push_back(machine.digest(true));
        }
        if (config.tier_policy == TierPolicy::jit_forced) {
            EXPECT_GT(machine.jit()->published(), 0u) << "nothing was compiled";
            if (expect_discards) {
                EXPECT_GT(machine.jit()->discards(), 0u) << "the cache never filled";
            }
        }
        if (reference.empty()) {
            reference = digests;
        }
        EXPECT_EQ(digests, reference) << "tier policy " << static_cast<u32>(config.tier_policy);
    }
}

// BEH-DET-001, BEH-DET-004, IMP-JIT-023: harts that do nothing to one
// another are each as deterministic as a hart alone, so a machine of them
// has the same state in every tier, though they share the code they run and
// the cache it is compiled into.
TEST(Harts, IndependentHartsAgreeBetweenTiers) {
    const std::vector<u32> program = {
        auipc(t1, 2), // each hart's own page of data
        slli(t0, a0, 12), add(t1, t1, t0),    lui(t2, 1),    li(t3, 0),
        add(t3, t3, t2),  sd(t3, t1, 0),      ld(t4, t1, 0), add(t3, t3, t4),
        addi(t2, t2, -1), bne(t2, zero, -20), wfi,           jal(zero, -4),
    };
    expect_tiers_agree(4, program, 30'000, 256, false);
}

// IMP-JIT-023, IMP-JIT-024: a code cache too small for what several harts
// run is discarded with no hart inside it, as often as it takes.
TEST(Harts, AFullCodeCacheIsDiscardedUnderSeveralHarts) {
    // Many small routines, called in turn, over and over.
    std::vector<u32> program = {li(s0, 0)};
    constexpr int routines = 48;
    for (int index = 0; index < routines; ++index) {
        program.push_back(jal(ra, i64{4} * (routines - index + 2 + index * 4)));
    }
    program.push_back(addi(s0, s0, 1));
    program.push_back(jal(zero, i64{-4} * (routines + 1)));
    for (int index = 0; index < routines; ++index) {
        program.push_back(addi(a2, a2, index));
        program.push_back(op(0, 4, a1, a1, a2));
        program.push_back(slli(a3, a1, 3));
        program.push_back(jalr(zero, ra, 0));
    }
    expect_tiers_agree(3, program, 6'000, 16, mym::has_jit());
}

// IMP-INV-001, IMP-INV-002, IMP-JIT-023: code that one hart writes over
// stops being run by another hart that was running it compiled.
TEST(Harts, CodeWrittenByOneHartIsRetiredForAnother) {
    if (thread_sanitizer) {
        GTEST_SKIP() << "the guest's store races with the other hart's fetch, as it means to";
    }
    for (const MachineConfig& config : policies(2)) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({
                                       bne(a0, zero, 40),
                                       // Hart 0: after a while, makes the routine return 2.
                                       lui(t2, 4),
                                       addi(t2, t2, -1),
                                       bne(t2, zero, -4),
                                       auipc(t0, 1),
                                       addi(t0, t0, -16), // the routine
                                       lui(t1, 0x200),
                                       addi(t1, t1, 0x593), // li a1, 2
                                       sw(t1, t0, 0),
                                       spin(),
                                       // Hart 1: calls the routine until it returns 2.
                                       auipc(s0, 1),
                                       addi(s0, s0, -40),
                                       li(s1, 2),
                                       jalr(ra, s0, 0),
                                       bne(a1, s1, -4),
                                       lui(t0, 0x100),
                                       lui(t1, 0x53),
                                       addi(t1, t1, 0x333), // power off, code 5
                                       sw(t1, t0, 0),
                                       spin(),
                                   }));
        machine.load_raw(ram_base + 0x1000, bytes_of({li(a1, 1), jalr(zero, ra, 0)}));
        const RunResult result = run_until(machine, StopReason::power_off, 100);
        EXPECT_EQ(result.reason, StopReason::power_off)
            << "tier policy " << static_cast<u32>(config.tier_policy);
        EXPECT_EQ(result.exit_code, 5u);
    }
}

// --- The SBI for several harts ----------------------------------------------------

constexpr u64 kernel_offset = 0x20'0000;
constexpr u64 kernel_code = ram_base + kernel_offset + mymtest::kernel_header_size;

constexpr u64 sbi_ipi = 0x73'5049;
constexpr u64 sbi_fence = 0x5246'4e43;
constexpr u64 sbi_hart = 0x48'534d;
constexpr i64 not_supported = -2;
constexpr i64 invalid_parameter = -3;
constexpr i64 invalid_address = -5;
constexpr i64 already_available = -6;

/// Where the kernel below has instructions that are not environment calls.
constexpr u64 kernel_idle = kernel_code + u64{4} * 16;

/// A machine of two harts in kernel boot whose kernel is sixteen environment
/// calls and then a loop, so that a test makes an SBI call from hart 0 by
/// setting its registers and stepping it.
struct KernelMachine {
    explicit KernelMachine(u32 harts = 2) : machine(config(harts)) {
        machine.load_kernel(mymtest::kernel_image(
            {ecall, ecall, ecall,           ecall,           ecall,           ecall,         ecall,
             ecall, ecall, ecall,           ecall,           ecall,           ecall,         ecall,
             ecall, ecall, addi(s0, s0, 1), addi(s0, s0, 1), addi(s0, s0, 1), jal(zero, -12)},
            kernel_offset));
        machine.step(0); // over the header
    }

    static MachineConfig config(u32 harts) {
        MachineConfig made;
        made.ram_mib = 4;
        made.hart_count = harts;
        return made;
    }

    /// Makes the call from hart 0, and returns its error and its value.
    std::pair<i64, u64> call(u64 extension, u64 function, u64 arg0 = 0, u64 arg1 = 0,
                             u64 arg2 = 0) {
        Hart& hart = machine.hart(0);
        hart.x[a7] = extension;
        hart.x[a6] = function;
        hart.x[a0] = arg0;
        hart.x[a1] = arg1;
        hart.x[a2] = arg2;
        machine.step(0);
        return {static_cast<i64>(hart.x[a0]), hart.x[a1]};
    }

    u64 status_of(u64 hart) { return call(sbi_hart, 2, hart).second; }

    Machine machine;
};

// BEH-BOOT-008, BEH-SBI-010: in a kernel boot hart 0 enters the kernel and
// the others are stopped, and execute nothing, until the kernel starts them.
TEST(HartsSbi, OnlyTheFirstHartEntersTheKernel) {
    KernelMachine m(3);
    EXPECT_EQ(m.status_of(0), mym::hsm::started);
    EXPECT_EQ(m.status_of(1), mym::hsm::stopped);
    EXPECT_EQ(m.status_of(2), mym::hsm::stopped);
    EXPECT_EQ(m.call(sbi_hart, 2, 3).first, invalid_parameter);
    for (const u32 hart : {1u, 2u}) {
        const u64 pc = m.machine.read_register(hart, mym::reg::pc);
        m.machine.step(hart);
        EXPECT_EQ(m.machine.read_register(hart, mym::reg::pc), pc);
        EXPECT_EQ(m.machine.hart(hart).retired(), 0u);
        EXPECT_EQ(m.machine.hart(hart).privilege, mym::privilege::supervisor);
        EXPECT_EQ(m.machine.read_register(hart, a0), hart);
    }
}

// BEH-SBI-010, IMP-THR-008: a stopped hart is started where the caller says,
// in S-mode, with its id in a0 and the caller's value in a1, translation off
// and interrupts off; and is so by the end of the slice it was asked in.
TEST(HartsSbi, StartsAStoppedHart) {
    KernelMachine m;
    EXPECT_EQ(m.call(sbi_hart, 0, 2, kernel_idle).first, invalid_parameter) << "no such hart";
    EXPECT_EQ(m.call(sbi_hart, 0, 0, kernel_idle).first, already_available) << "the caller";
    EXPECT_EQ(m.call(sbi_hart, 0, 1, 0x1000).first, invalid_address);
    EXPECT_EQ(m.status_of(1), mym::hsm::stopped);

    Hart& second = m.machine.hart(1);
    second.csr_write(csr::sstatus, mym::mstatus::sie, false);
    EXPECT_EQ(m.call(sbi_hart, 0, 1, kernel_idle, 0x1234'5678).first, 0);
    // What a slice leaves posted to a hart is done by the slice's end.
    EXPECT_EQ(m.status_of(1), mym::hsm::started);
    EXPECT_EQ(m.call(sbi_hart, 0, 1, kernel_idle).first, already_available);
    EXPECT_EQ(m.machine.read_register(1, mym::reg::pc), kernel_idle);

    m.machine.step(1);
    EXPECT_EQ(m.machine.read_register(1, mym::reg::pc), kernel_idle + 4);
    EXPECT_EQ(m.machine.read_register(1, a0), 1u);
    EXPECT_EQ(m.machine.read_register(1, a1), 0x1234'5678u);
    EXPECT_EQ(second.privilege, mym::privilege::supervisor);
    EXPECT_EQ(second.satp, 0u);
    EXPECT_EQ(second.mstatus & mym::mstatus::sie, 0u);
    EXPECT_EQ(m.machine.read_register(1, s0), 1u) << "it executes";
}

// BEH-SBI-010: a hart that stops itself executes nothing more, and can be
// started again.
TEST(HartsSbi, AHartStopsItself) {
    KernelMachine m;
    m.call(sbi_hart, 1);
    Hart& first = m.machine.hart(0);
    EXPECT_EQ(first.hsm_state.load(), mym::hsm::stopped);
    const u64 retired = first.retired();
    m.machine.step(0);
    m.machine.step(0);
    EXPECT_EQ(first.retired(), retired);
    // With every hart stopped, a slice is idle.
    EXPECT_EQ(m.machine.run(10).reason, StopReason::idle);
}

// BEH-SBI-010: a suspend that keeps the hart's state is a wait for an
// interrupt; one that does not is not offered.
TEST(HartsSbi, SuspendIsAWait) {
    KernelMachine m;
    EXPECT_EQ(m.call(sbi_hart, 3, 0x8000'0000u).first, not_supported);
    EXPECT_EQ(m.call(sbi_hart, 3, 5).first, invalid_parameter);
    Hart& first = m.machine.hart(0);
    EXPECT_FALSE(first.waiting);
    EXPECT_EQ(m.call(sbi_hart, 3, 0).first, 0);
    EXPECT_TRUE(first.waiting);
    EXPECT_EQ(first.hsm_state.load(), mym::hsm::suspended);
    // An interrupt that is pending and enabled ends it, taken or not.
    first.csr_write(csr::sie, mym::interrupt::ssi, false);
    first.csr_write(csr::sip, mym::interrupt::ssi, false);
    const u64 pc = first.pc;
    first.x[a7] = 0; // the next call is to nothing
    m.machine.step(0);
    EXPECT_FALSE(first.waiting);
    EXPECT_EQ(first.hsm_state.load(), mym::hsm::started);
    EXPECT_EQ(first.pc, pc + 4);
}

// BEH-SBI-008: an IPI is a supervisor software interrupt pending on each
// hart named, the caller among them.
TEST(HartsSbi, SendsAnIpi) {
    KernelMachine m(3);
    Hart& first = m.machine.hart(0);
    Hart& second = m.machine.hart(1);
    EXPECT_EQ(m.call(sbi_ipi, 0, 1, 3).first, invalid_parameter) << "the base is no hart";
    EXPECT_EQ(m.call(sbi_ipi, 0, 0b1000, 0).first, invalid_parameter) << "the mask names none";
    EXPECT_EQ(m.call(sbi_ipi, 0, 0b100, 1).first, invalid_parameter);
    EXPECT_EQ(first.mip & mym::interrupt::ssi, 0u);

    // To itself.
    EXPECT_EQ(m.call(sbi_ipi, 0, 0b1, 0).first, 0);
    EXPECT_NE(first.mip & mym::interrupt::ssi, 0u);

    // To a hart that is stopped: it gets none.
    EXPECT_EQ(m.call(sbi_ipi, 0, 0b1, 1).first, 0);
    m.machine.step(1);
    EXPECT_EQ(second.mip & mym::interrupt::ssi, 0u);

    // To every hart, of which hart 1 is now started.
    EXPECT_EQ(m.call(sbi_hart, 0, 1, kernel_idle).first, 0);
    m.machine.step(1);
    EXPECT_EQ(m.call(sbi_ipi, 0, 0, ~u64{0}).first, 0);
    EXPECT_NE(second.mip & mym::interrupt::ssi, 0u) << "BEH-TIME-007: by the slice's end";
    EXPECT_EQ(m.machine.hart(2).mip & mym::interrupt::ssi, 0u) << "still stopped";
}

// BEH-SBI-009, IMP-THR-007, IMP-THR-008: a remote fence has each hart named
// forget its cached translations before it executes anything more.
TEST(HartsSbi, ARemoteFenceFlushesTheHartsNamed) {
    KernelMachine m;
    Hart& first = m.machine.hart(0);
    Hart& second = m.machine.hart(1);
    EXPECT_EQ(m.call(sbi_hart, 0, 1, kernel_idle).first, 0);
    m.machine.step(1);
    const auto cached = [](Hart& hart) -> u64& { return hart.tlb[1][7].read_tag; };

    EXPECT_EQ(m.call(sbi_fence, 1, 0b10, 2).first, invalid_parameter);
    EXPECT_EQ(m.call(sbi_fence, 0, 0b11, 0).first, 0) << "a fence of instructions needs nothing";

    for (const u64 function : {u64{1}, u64{2}}) {
        cached(first) = 0x7000;
        cached(second) = 0x7000;
        EXPECT_EQ(m.call(sbi_fence, function, 0b10, 0).first, 0);
        EXPECT_EQ(cached(first), 0x7000u) << "not asked of the caller";
        EXPECT_EQ(cached(second), Hart::no_page);

        cached(first) = 0x7000;
        cached(second) = 0x7000;
        EXPECT_EQ(m.call(sbi_fence, function, 0, ~u64{0}).first, 0);
        EXPECT_EQ(cached(first), Hart::no_page);
        EXPECT_EQ(cached(second), Hart::no_page);
    }
}

// BEH-SBI-008 to 010, BEH-BOOT-008, IMP-THR-005, IMP-THR-007: a kernel on
// hart 0 starts hart 1, which was stopped and asleep; each then fences and
// interrupts the other while both run, neither waiting for the other for
// ever; and hart 1 shuts the machine down.
TEST(HartsSbi, AKernelStartsAndCallsAnotherHart) {
    const std::vector<u8> kernel = mymtest::kernel_image(
        {
            // Hart 0: start hart 1 at the code below, with 0x55 for it.
            auipc(a1, 0),
            addi(a1, a1, 64),
            li(a0, 1),
            li(a2, 0x55),
            lui(a7, 0x485), // "HSM"
            addi(a7, a7, 0x34d),
            li(a6, 0),
            ecall,
            // Then fence it, over and over.
            lui(a7, 0x52465), // "RFNC"
            addi(a7, a7, -0x1bd),
            li(a6, 1),
            li(a0, 2), // hart 1
            li(a1, 0),
            ecall,
            jal(zero, -12),
            nop(),
            // Hart 1: keep what it was given.
            addi(s0, a1, 0),
            addi(s1, a0, 0),
            // Interrupt and fence hart 0 a few hundred times.
            li(t2, 400),
            lui(a7, 0x735), // "sPI"
            addi(a7, a7, 0x049),
            li(a6, 0),
            li(a0, 1), // hart 0
            li(a1, 0),
            ecall,
            lui(a7, 0x52465),
            addi(a7, a7, -0x1bd),
            li(a6, 1),
            li(a0, 1),
            li(a1, 0),
            ecall,
            addi(t2, t2, -1),
            bne(t2, zero, -52),
            // And shut down.
            lui(a7, 0x53525), // "SRST"
            addi(a7, a7, 0x354),
            li(a6, 0),
            li(a0, 0),
            li(a1, 0),
            ecall,
            spin(),
        },
        kernel_offset);
    for (TierPolicy policy :
         {TierPolicy::interpreter_only, TierPolicy::jit_forced, TierPolicy::automatic}) {
        if (policy != TierPolicy::interpreter_only && !mym::has_jit()) {
            continue;
        }
        MachineConfig config = KernelMachine::config(2);
        config.tier_policy = policy;
        config.jit_threshold = 1;
        Machine machine(config);
        machine.load_kernel(kernel);
        const RunResult result = run_until(machine, StopReason::power_off, 200, 100);
        EXPECT_EQ(result.reason, StopReason::power_off)
            << "tier policy " << static_cast<u32>(policy);
        EXPECT_EQ(result.hart, 1u);
        EXPECT_EQ(machine.read_register(1, s0), 0x55u);
        EXPECT_EQ(machine.read_register(1, s1), 1u);
        EXPECT_EQ(machine.hart(1).privilege, mym::privilege::supervisor);
        EXPECT_NE(machine.hart(0).mip & mym::interrupt::ssi, 0u) << "the IPIs arrived";
    }
}

} // namespace
