// The JIT: its front end and optimiser on their own, and tier equivalence of
// whole machines (pillar 4 at the size of a unit test). The guest test
// runner makes the same comparison on every guest program; these are the
// cases small enough, or awkward enough, to write out here.
//
// A host with no JIT backend still builds and tests the front end and the
// optimiser, and compares the interpreter with itself.

#include "guest_code.hpp"
#include "random_program.hpp"

#include "core/decode.hpp"
#include "core/host/executable_memory.hpp"
#include "core/jit/ir.hpp"
#include "core/jit/jit.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace rv;
using mym::Machine;
using mym::MachineConfig;
using mym::TierPolicy;
using mym::u32;
using mym::u64;
using mym::u8;
using mymtest::ram_base;

namespace {

/// The tier policies to compare: the interpreter, which is the reference,
/// and whatever else this build can run.
std::vector<MachineConfig> policies(u32 cache_kib = 256) {
    MachineConfig config = mymtest::small_config();
    config.instructions_per_tick = 1; // a tick is an instruction
    config.tier_policy = TierPolicy::interpreter_only;
    std::vector<MachineConfig> all{config};
    if (mym::has_jit()) {
        config.jit_cache_kib = cache_kib;
        config.tier_policy = TierPolicy::jit_forced;
        all.push_back(config);
        // VER-TIER-002: `auto`, with compilation started at once.
        config.tier_policy = TierPolicy::automatic;
        config.jit_threshold = 1;
        config.jit_threads = 1;
        all.push_back(config);
    }
    return all;
}

/// Slice lengths that put boundaries everywhere: inside blocks, on them,
/// and one instruction apart.
constexpr std::array<u64, 12> awkward_slices = {1, 2, 3, 5, 1, 7, 11, 64, 1, 13, 100, 257};

/// VER-TIER-001, INT-CFG-004: runs a machine of every tier policy for `total` ticks in
/// slices, and expects the same state digest, RAM included, at every slice
/// boundary. `prepare` loads each machine. Returns the last digest, so that
/// a test can also say what a run must have done.
u64 expect_tiers_agree(const std::function<void(Machine&)>& prepare, u64 total,
                       std::span<const u64> slices = awkward_slices, u32 cache_kib = 256) {
    std::vector<u64> reference;
    u64 last = 0;
    for (const MachineConfig& config : policies(cache_kib)) {
        Machine machine(config);
        prepare(machine);
        std::vector<u64> digests;
        u64 done = 0;
        for (std::size_t index = 0; done < total; ++index) {
            const u64 slice = std::min(slices[index % slices.size()], total - done);
            const mym::RunResult result = machine.run(slice);
            done += slice;
            digests.push_back(machine.digest(true));
            if (result.reason == mym::StopReason::power_off) {
                break;
            }
        }
        if (config.tier_policy == TierPolicy::jit_forced) {
            EXPECT_GT(machine.jit()->published(), 0u) << "nothing was compiled";
        }
        if (reference.empty()) {
            reference = digests;
            last = digests.back();
            continue;
        }
        EXPECT_EQ(digests.size(), reference.size());
        for (std::size_t index = 0; index < std::min(digests.size(), reference.size()); ++index) {
            if (digests[index] != reference[index]) {
                ADD_FAILURE() << "tier policy " << static_cast<u32>(config.tier_policy)
                              << " differs from the interpreter at slice boundary " << index;
                break;
            }
        }
    }
    return last;
}

std::vector<u8> bytes_of(const std::vector<u32>& words) {
    std::vector<u8> bytes;
    for (const u32 word : words) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            bytes.push_back(static_cast<u8>(word >> shift));
        }
    }
    return bytes;
}

std::function<void(Machine&)> loads(const std::vector<u32>& words) {
    return [bytes = bytes_of(words)](Machine& machine) { machine.load_raw(ram_base, bytes); };
}

// Registers and instructions that guest_code.hpp has no name for.
constexpr u32 s2 = 18, s3 = 19, s4 = 20;
constexpr u32 srli(u32 rd, u32 rs1, u32 shamt) noexcept {
    return op_imm(shamt, 5, rd, rs1);
}
constexpr u32 blt(u32 rs1, u32 rs2, mym::i64 offset) noexcept {
    return branch(4, rs1, rs2, offset);
}
constexpr u32 sd_at(u32 rs2, u32 rs1, mym::i64 offset) noexcept {
    return sd(rs2, rs1, offset);
}
/// Writes 0x5555 to the power device: powers off with exit code 0.
std::vector<u32> power_off() {
    return {lui(t0, 0x100), lui(t1, 5), addi(t1, t1, 0x555), sw(t1, t0, 0)};
}

// Every instruction that computes on integer registers, by the fields that
// make it: X(funct7, funct3, major opcode).
struct RegisterOp {
    u32 funct7;
    u32 funct3;
    u32 opcode;
};
constexpr RegisterOp register_ops[] = {
    // RV64I
    {0x00, 0, 0x33},
    {0x20, 0, 0x33},
    {0x00, 1, 0x33},
    {0x00, 2, 0x33},
    {0x00, 3, 0x33},
    {0x00, 4, 0x33},
    {0x00, 5, 0x33},
    {0x20, 5, 0x33},
    {0x00, 6, 0x33},
    {0x00, 7, 0x33},
    {0x00, 0, 0x3b},
    {0x20, 0, 0x3b},
    {0x00, 1, 0x3b},
    {0x00, 5, 0x3b},
    {0x20, 5, 0x3b},
    // M
    {0x01, 0, 0x33},
    {0x01, 1, 0x33},
    {0x01, 2, 0x33},
    {0x01, 3, 0x33},
    {0x01, 4, 0x33},
    {0x01, 5, 0x33},
    {0x01, 6, 0x33},
    {0x01, 7, 0x33},
    {0x01, 0, 0x3b},
    {0x01, 4, 0x3b},
    {0x01, 5, 0x3b},
    {0x01, 6, 0x3b},
    {0x01, 7, 0x3b},
    // Zicond
    {0x07, 5, 0x33},
    {0x07, 7, 0x33},
    // Zba
    {0x10, 2, 0x33},
    {0x10, 4, 0x33},
    {0x10, 6, 0x33},
    {0x04, 0, 0x3b},
    {0x10, 2, 0x3b},
    {0x10, 4, 0x3b},
    {0x10, 6, 0x3b},
    // Zbb
    {0x20, 7, 0x33},
    {0x20, 6, 0x33},
    {0x20, 4, 0x33},
    {0x05, 4, 0x33},
    {0x05, 5, 0x33},
    {0x05, 6, 0x33},
    {0x05, 7, 0x33},
    {0x30, 1, 0x33},
    {0x30, 5, 0x33},
    {0x30, 1, 0x3b},
    {0x30, 5, 0x3b},
    // Zbs
    {0x24, 1, 0x33},
    {0x24, 5, 0x33},
    {0x34, 1, 0x33},
    {0x14, 1, 0x33},
    // Zbc and Zbkb, which the interpreter does for compiled code
    {0x05, 1, 0x33},
    {0x04, 4, 0x33},
    {0x04, 7, 0x33},
    {0x04, 4, 0x3b},
};

// And those with an immediate, as whole words with rd = a2, rs1 = a0.
constexpr u32 immediate_ops[] = {
    0x00050613, // addi a2, a0, 0
    0xfff50613, // addi a2, a0, -1
    0x7ff52613, // slti a2, a0, 2047
    0x80053613, // sltiu a2, a0, -2048
    0x0aa54613, // xori a2, a0, 0xaa
    0x55556613, // ori a2, a0, 0x555
    0x0ff57613, // andi a2, a0, 0xff
    0x03f51613, // slli a2, a0, 63
    0x00155613, // srli a2, a0, 1
    0x42155613, // srai a2, a0, 33
    0x0015061b, // addiw a2, a0, 1
    0x01f5161b, // slliw a2, a0, 31
    0x0075561b, // srliw a2, a0, 7
    0x4035561b, // sraiw a2, a0, 3
    0x0835161b, // slli.uw a2, a0, 3
    0x60051613, // clz a2, a0
    0x60151613, // ctz a2, a0
    0x60251613, // cpop a2, a0
    0x6005161b, // clzw a2, a0
    0x6015161b, // ctzw a2, a0
    0x6025161b, // cpopw a2, a0
    0x60451613, // sext.b a2, a0
    0x60551613, // sext.h a2, a0
    0x6b855613, // rev8 a2, a0
    0x28755613, // orc.b a2, a0
    0x60d55613, // rori a2, a0, 13
    0x6055561b, // roriw a2, a0, 5
    0x48751613, // bclri a2, a0, 7
    0x4a755613, // bexti a2, a0, 39
    0x68051613, // binvi a2, a0, 0
    0x2bf51613, // bseti a2, a0, 63
};

constexpr u64 interesting[] = {
    0,
    1,
    2,
    63,
    64,
    0x7fff'ffff,
    0x8000'0000,
    0xffff'ffff,
    0x1'0000'0000,
    0x7fff'ffff'ffff'ffff,
    0x8000'0000'0000'0000,
    0xffff'ffff'ffff'ffff,
    0xffff'ffff'8000'0000,
    0x0123'4567'89ab'cdef,
    0xfedc'ba98'7654'3210,
    0xffff'ffff'ffff'fffe,
};

} // namespace

// --- Whole machines -----------------------------------------------------------

// VER-TIER-001, BEH-DET-001, IMP-SEAM-003, BEH-ISA-002: every integer
// operation the JIT lowers gives what the interpreter gives, for operands
// at the edges, with the destination apart from the operands and the same
// as each. The loop it is in runs often enough to be compiled under `auto`.
TEST(Jit, IntegerOperationsMatchTheInterpreter) {
    // s0 points at the table of operands; s2 and s3 are indices into it;
    // s4 gathers every result.
    std::vector<u32> program = {
        0, // auipc and addi that point s0 at the table, filled in below
        0,
        li(s2, 0),
        // outer:
        li(s3, 0),
        // inner:
    };
    const std::size_t outer = 3;
    const std::size_t inner = program.size();
    const auto fold = [&program](u32 result) {
        program.push_back(op(0, 4, s4, s4, result)); // xor
        program.push_back(op_imm(0x601, 5, s4, s4)); // rori s4, s4, 1
    };
    const auto reload = [&program] {
        program.push_back(slli(t0, s2, 3));
        program.push_back(add(t0, t0, s0));
        program.push_back(ld(a0, t0, 0));
        program.push_back(slli(t0, s3, 3));
        program.push_back(add(t0, t0, s0));
        program.push_back(ld(a1, t0, 0));
    };
    reload();
    u32 turn = 0;
    for (const RegisterOp& each : register_ops) {
        const auto word = [&each](u32 rd, u32 rs1, u32 rs2) {
            return mym::encode::r_type(each.funct7, rs2, rs1, each.funct3, rd, each.opcode);
        };
        // The destination in a register of its own, and then as one operand
        // and as the other, and with x0 for each operand.
        const u32 rd = turn % 2 == 0 ? a2 : 28 + turn % 4;
        program.push_back(word(rd, a0, a1));
        fold(rd);
        program.push_back(word(a0, a0, a1));
        fold(a0);
        program.push_back(word(a1, a0, a1));
        fold(a1);
        program.push_back(word(a3, a1, a1));
        fold(a3);
        program.push_back(word(a4, zero, a1));
        fold(a4);
        program.push_back(word(a5, a0, zero));
        fold(a5);
        program.push_back(word(zero, a0, a1));
        reload();
        ++turn;
    }
    for (const u32 word : immediate_ops) {
        program.push_back(word);
        fold(a2);
        program.push_back((word & ~(31u << 7)) | (a0 << 7)); // into its own operand
        fold(a0);
        reload();
    }
    const auto count = static_cast<mym::i64>(std::size(interesting));
    program.push_back(addi(s3, s3, 1));
    program.push_back(li(t1, count));
    const auto back_to = [&program](std::size_t target) {
        return (static_cast<mym::i64>(target) - static_cast<mym::i64>(program.size())) * 4;
    };
    // The loops are too long for a branch to span: branch over a jump.
    program.push_back(beq(s3, t1, 8));
    program.push_back(jal(zero, back_to(inner)));
    program.push_back(addi(s2, s2, 1));
    program.push_back(beq(s2, t1, 8));
    program.push_back(jal(zero, back_to(outer)));
    for (const u32 word : power_off()) {
        program.push_back(word);
    }
    program.push_back(spin());
    const std::size_t table = program.size();
    const auto offset = static_cast<u32>(table * 4);
    program[0] = auipc(s0, (offset + 0x800) >> 12);
    program[1] = addi(s0, s0, static_cast<mym::i64>(offset) - (((offset + 0x800) >> 12) << 12));
    for (const u64 value : interesting) {
        program.push_back(static_cast<u32>(value));
        program.push_back(static_cast<u32>(value >> 32));
    }
    constexpr u64 slices[] = {1000, 1, 7919, 3, 10007};
    expect_tiers_agree(loads(program), 600'000, slices);

    // And the interpreter is right about it: spot checks of what the loop
    // computes are in the interpreter's own tests; here, that it ran to its
    // end.
    MachineConfig config = policies().back();
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of(program));
    EXPECT_EQ(machine.run(600'000).reason, mym::StopReason::power_off);
}

// VER-TIER-001, IMP-JIT-021, IMP-JIT-022, BEH-RUN-001: a slice ends at the
// same instruction in either tier, whatever its length, including in the
// middle of a block and of a loop.
TEST(Jit, SlicesEndOnTheSameInstruction) {
    const std::vector<u32> program = {
        li(a0, 0),
        li(a1, 1000),
        // loop: a block of several instructions
        addi(a0, a0, 1),
        add(a2, a2, a0),
        slli(a3, a2, 1),
        op(0, 4, a4, a4, a3),
        blt(a0, a1, -16),
        spin(),
    };
    for (const u64 length : {u64{1}, u64{2}, u64{3}, u64{4}, u64{6}, u64{17}}) {
        const u64 slices[] = {length};
        expect_tiers_agree(loads(program), 120, slices);
    }
}

// VER-TIER-001, IMP-JIT-026, IMP-SEAM-002, IMP-SEAM-004: a trap in the
// middle of a block leaves exactly the state of the instruction that
// trapped: registers written before it are written, the count of retired
// instructions is that of the ones before it, and nothing after it happened.
TEST(Jit, TrapsInsideABlockArePrecise) {
    const std::vector<u32> program = {
        auipc(t0, 0),
        addi(t0, t0, 0x40),
        csrw(mym::csr::mtvec, t0),
        li(a0, 1),
        li(a1, 2),
        li(s0, -8), // an address nothing is at
        addi(a0, a0, 10),
        ld(a2, s0, 0), // traps
        addi(a1, a1, 10),
        spin(),
        nop(),
        nop(),
        nop(),
        nop(),
        nop(),
        nop(),
        // 0x40: the handler
        csrr(a3, mym::csr::mepc),
        csrr(a4, mym::csr::mcause),
        csrr(a5, mym::csr::minstret),
        spin(),
    };
    expect_tiers_agree(loads(program), 60);
    for (const MachineConfig& config : policies()) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of(program));
        machine.run(60);
        EXPECT_EQ(machine.hart(0).x[a0], 11u);
        EXPECT_EQ(machine.hart(0).x[a1], 2u);
        EXPECT_EQ(machine.hart(0).x[a3], ram_base + 28);
        EXPECT_EQ(machine.hart(0).x[a4], mym::cause::load_access);
        EXPECT_EQ(machine.hart(0).x[a5], 9u) << "seven before the trap, and two in the handler";
    }
}

// VER-TIER-001, IMP-INV-001, IMP-INV-002, BEH-ISA-002: a guest that writes
// over its own instructions executes the new ones, with no fence.i, whether
// they are in the page the store is in or another, and whether or not the
// store is in the code that is running.
TEST(Jit, SelfModifyingCodeTakesEffectAtOnce) {
    // The instruction at `patched` adds 1 to a0 and is then overwritten by
    // one that adds 2, and so on round the loop; the store is just before
    // the instruction it changes, in the same block.
    const u32 add1 = addi(a0, a0, 1);
    const u32 add2 = addi(a0, a0, 2);
    const std::vector<u32> program = {
        auipc(s0, 0),
        li(a1, 0),
        li(a2, 50),
        lui(t0, add2 >> 12),
        addi(t0, t0, static_cast<mym::i64>(add2 & 0xfff)),
        lui(t1, add1 >> 12),
        addi(t1, t1, static_cast<mym::i64>(add1 & 0xfff)),
        // loop:
        sw(t0, s0, 32),
        add1, // at 32: patched
        sw(t1, s0, 32),
        addi(a1, a1, 1),
        blt(a1, a2, -16),
        // A store to another page, of code that then runs.
        lui(s1, 0x1),
        add(s1, s1, s0),
        sw(t0, s1, 0),
        lui(t2, 0x8067), // jalr x0, 0(ra), in pieces
        srli(t2, t2, 12),
        sw(t2, s1, 4),
        jalr(ra, s1, 0),
        sw(t1, s1, 0),
        jalr(ra, s1, 0),
        spin(),
    };
    expect_tiers_agree(loads(program), 400);
    const u64 slices[] = {1};
    expect_tiers_agree(loads(program), 100, slices);

    for (const MachineConfig& config : policies()) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of(program));
        machine.run(400);
        // Each turn of the loop runs the instruction as the store just
        // before it left it, which is the one that adds 2; then once more
        // of each from the other page.
        EXPECT_EQ(machine.hart(0).x[a0], 50u * 2 + 2 + 1);
    }
}

// IMP-INV-003, INT-DBG-001: a write through the debugging interface retires
// the code compiled from what it overwrites.
TEST(Jit, DebuggerWritesRetireCompiledCode) {
    const std::vector<u32> program = {
        li(a1, 0),
        addi(a0, a0, 1), // 4: rewritten from outside
        addi(a1, a1, 1),
        jal(zero, -8),
    };
    for (const MachineConfig& config : policies()) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of(program));
        machine.run(301);
        EXPECT_EQ(machine.hart(0).x[a0], 100u);
        const std::vector<u8> replacement = bytes_of({addi(a0, a0, 5)});
        machine.write_memory(ram_base + 4, replacement);
        machine.run(300);
        EXPECT_EQ(machine.hart(0).x[a0], 100u + 500u);
    }
}

// IMP-JIT-006, IMP-INV-004, VER-TIER-001: the same code, run in another
// privilege mode and with floating point switched on and off, is compiled
// for each, and what was compiled for one is not run for another.
TEST(Jit, CodeIsCompiledForATranslationContext) {
    // A routine that uses a floating-point load, which traps while FS is
    // off; M-mode calls it with FS off and on, and then U-mode does.
    const std::vector<u32> program = {
        auipc(t0, 0),
        addi(t0, t0, 0x80),
        csrw(mym::csr::mtvec, t0),
        auipc(s0, 0),
        addi(s0, s0, 0x100 - 12),
        jal(ra, 0x60 - 20), // FS off: the load traps
        lui(t1, 2),         // FS = initial
        csrrs(zero, mym::csr::mstatus, t1),
        jal(ra, 0x60 - 32),
        // Everything allowed to U-mode, then down to it.
        li(t1, -1),
        csrw(mym::csr::pmpaddr0, t1),
        li(t1, 0x1f),
        csrw(mym::csr::pmpcfg0, t1),
        auipc(t1, 0),
        addi(t1, t1, 16),
        csrw(mym::csr::mepc, t1),
        mret,
        jal(ra, 0x60 - 68), // in U-mode
        ecall,
        spin(),
        nop(),
        nop(),
        nop(),
        nop(),
        // 0x60: the routine
        addi(a0, a0, 1),
        load_fp(3, 1, s0, 0), // fld f1, 0(s0)
        addi(a0, a0, 1),
        jalr(zero, ra, 0),
        nop(),
        nop(),
        nop(),
        nop(),
        // 0x80: the handler counts the trap and steps over it
        addi(a5, a5, 1),
        csrr(t2, mym::csr::mepc),
        addi(t2, t2, 4),
        csrw(mym::csr::mepc, t2),
        mret,
    };
    expect_tiers_agree(loads(program), 200);
    const u64 slices[] = {1, 1, 2};
    expect_tiers_agree(loads(program), 200, slices);
    for (const MachineConfig& config : policies()) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of(program));
        machine.run(200);
        EXPECT_EQ(machine.hart(0).x[a0], 6u);
        EXPECT_EQ(machine.hart(0).x[a5], 2u) << "the load with FS off, and the ecall";
    }
}

// VER-TIER-001, IMP-JIT-006, IMP-MEM-001: under Sv39, with the same physical
// code mapped at two virtual addresses and a page remapped while it runs.
TEST(Jit, PagedCodeMatchesTheInterpreter) {
    // Code at 0x2000 from the start of RAM is mapped at two virtual pages;
    // it adds what auipc gives, so the result tells them apart.
    const std::vector<u32> routine = {
        auipc(t0, 0),
        add(a0, a0, t0),
        addi(a1, a1, 1),
        jalr(zero, ra, 0),
    };
    constexpr u64 first = 0x10000;
    constexpr u64 second = 0x20000;
    const std::vector<u32> supervisor = {
        lui(s0, first >> 12), jalr(ra, s0, 0), lui(s0, second >> 12), jalr(ra, s0, 0),
        lui(s0, first >> 12), jalr(ra, s0, 0), jal(zero, -24),
    };
    const auto prepare = [&](Machine& machine) {
        machine.load_raw(ram_base + 0x1000, bytes_of(supervisor));
        machine.load_raw(ram_base + 0x2000, bytes_of(routine));
    };
    const auto map_all = [&](Machine& machine) {
        // Page tables by hand, at 0x10000 from the start of RAM: one
        // gigapage for RAM itself, and the two pages.
        const u64 root = ram_base + 0x10000;
        const auto write = [&machine](u64 address, u64 value) {
            u8 bytes[8];
            mym::store_le(bytes, value);
            machine.write_memory(address, bytes);
        };
        constexpr u64 leaf = 0xcf; // valid, readable, writable, executable, accessed, dirty
        write(root + 16, ((ram_base >> 12) << 10) | leaf);
        write(root, (((root + 0x1000) >> 12) << 10) | 1);
        write(root + 0x1000, (((root + 0x2000) >> 12) << 10) | 1);
        write(root + 0x2000 + 8 * (first >> 12), (((ram_base + 0x2000) >> 12) << 10) | leaf);
        write(root + 0x2000 + 8 * (second >> 12), (((ram_base + 0x2000) >> 12) << 10) | leaf);
        machine.write_csr(0, mym::csr::pmpaddr0, ~u64{0});
        machine.write_csr(0, mym::csr::pmpcfg0, 0x1f);
        machine.write_csr(0, mym::csr::satp, (u64{8} << 60) | (root >> 12));
        machine.hart(0).privilege = mym::privilege::supervisor;
        machine.hart(0).context_changed();
        machine.write_register(0, mym::reg::pc, ram_base + 0x1000);
    };
    const auto both = [&](Machine& machine) {
        prepare(machine);
        map_all(machine);
    };
    expect_tiers_agree(both, 500);
    for (const MachineConfig& config : policies()) {
        Machine machine(config);
        both(machine);
        machine.run(500);
        EXPECT_GT(machine.hart(0).x[a1], 50u) << "the routine did not run";
        EXPECT_EQ(machine.hart(0).privilege, mym::privilege::supervisor);
    }
}

// IMP-MEM-008: fetches and data accesses have TLBs of their own. A load from
// a page that would share an entry with the page being executed leaves the
// fetch TLB as it was.
TEST(Jit, FetchesAndDataDoNotShareATlb) {
    MachineConfig config = mymtest::small_config();
    config.ram_mib = 4;
    config.tier_policy = TierPolicy::interpreter_only;
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of({ld(a0, s0, 0), ld(a1, s0, 8), spin()}));
    // 512 pages on: the same place in a TLB of 512 entries.
    const u64 data = ram_base + mym::HartState::tlb_entries * mym::platform::page_size;
    machine.write_register(0, s0, data);
    machine.run(1);
    const mym::Hart& hart = machine.hart(0);
    EXPECT_EQ(hart.fetch_tlb[2][0].tag, ram_base);
    EXPECT_EQ(hart.tlb[3][0].read_tag, data);
}

// IMP-MEM-009, IMP-JIT-007, BEH-DET-001, INT-DBG-005, VER-TIER-001: when the
// page tables are consulted does not depend on the tier, on whether code was
// compiled from a page, or on the trace. A guest takes write permission away
// from a page it has stored to, and does not flush: its next store still
// goes, in every tier and with the trace on, though the page is one whose
// stores are being noticed; after sfence.vma the store faults.
TEST(Jit, TheTlbIsTheSameInEveryTier) {
    constexpr u64 virtual_page = 0x10000;
    constexpr u64 physical_page = ram_base + 0x2000;
    constexpr u64 root = ram_base + 0x10000;
    constexpr u64 pte = root + 0x2000 + 8 * (virtual_page >> 12);
    const std::vector<u32> program = {
        lui(s0, virtual_page >> 12),
        li(t0, 1),
        sd(t0, s0, 0x400), // puts the page in the TLB, writable
        ld(t1, s1, 0),
        op_imm(imm(-5), 7, t1, t1), // andi t1, t1, ~W
        sd(t1, s1, 0),              // the page is read-only now, and nothing is flushed
        sd(t0, s0, 0x408),          // so this still goes
        sfence_vma,
        sd(t0, s0, 0x410), // and this faults
        addi(a0, a0, 1),
        spin(),
    };
    const std::vector<u32> handler = {
        addi(a5, a5, 1), csrr(t2, mym::csr::mepc), addi(t2, t2, 4), csrw(mym::csr::mepc, t2), mret,
    };
    const auto prepare = [&](Machine& machine) {
        machine.load_raw(physical_page, bytes_of(program));
        machine.load_raw(ram_base + 0x3000, bytes_of(handler));
        const auto write = [&machine](u64 address, u64 value) {
            u8 bytes[8];
            mym::store_le(bytes, value);
            machine.write_memory(address, bytes);
        };
        constexpr u64 leaf = 0xcf; // valid, readable, writable, executable, accessed, dirty
        write(root + 16, ((ram_base >> 12) << 10) | leaf);
        write(root, (((root + 0x1000) >> 12) << 10) | 1);
        write(root + 0x1000, (((root + 0x2000) >> 12) << 10) | 1);
        write(pte, ((physical_page >> 12) << 10) | leaf);
        machine.write_csr(0, mym::csr::mtvec, ram_base + 0x3000);
        machine.write_csr(0, mym::csr::pmpaddr0, ~u64{0});
        machine.write_csr(0, mym::csr::pmpcfg0, 0x1f);
        machine.write_csr(0, mym::csr::satp, (u64{8} << 60) | (root >> 12));
        machine.hart(0).privilege = mym::privilege::supervisor;
        machine.hart(0).context_changed();
        machine.write_register(0, mym::reg::pc, virtual_page);
        machine.write_register(0, s1, pte);
    };
    expect_tiers_agree(prepare, 60);
    const u64 slices[] = {1};
    const u64 expected = expect_tiers_agree(prepare, 60, slices);

    const auto check = [&](Machine& machine) {
        EXPECT_EQ(machine.hart(0).x[a5], 1u) << "only the store after the flush faults";
        EXPECT_EQ(machine.hart(0).x[a0], 1u);
        u8 bytes[8];
        machine.read_memory(physical_page + 0x408, bytes);
        EXPECT_EQ(mym::load_le<u64>(bytes), 1u);
    };
    for (const MachineConfig& config : policies()) {
        Machine machine(config);
        prepare(machine);
        machine.run(60);
        check(machine);
    }
    // And with the trace on, which also has stores noticed.
    Machine traced(policies().front());
    prepare(traced);
    traced.set_trace(true);
    std::vector<u8> records(mym::trace::max_record_size);
    for (int slice = 0; slice < 60; ++slice) {
        traced.run(1);
        while (traced.trace_read(records.data(), records.size()) != 0) {
        }
    }
    check(traced);
    EXPECT_EQ(traced.digest(true), expected);
}

// VER-TIER-001, BEH-DET-001, IMP-JIT-022, BEH-TIME-004: a timer interrupt is
// taken at the same instruction in either tier, and the handler's return
// goes on in the loop it interrupted.
TEST(Jit, InterruptsArriveAtTheSameInstruction) {
    const std::vector<u32> program = {
        auipc(t0, 0),
        addi(t0, t0, 0x60),
        csrw(mym::csr::mtvec, t0),
        lui(s0, 0x2004), // mtimecmp
        li(t1, 37),
        sd_at(t1, s0, 0),
        li(t1, 0x80), // MTIE
        csrw(mym::csr::mie, t1),
        csrrsi(zero, mym::csr::mstatus, 8), // MIE
        // loop:
        addi(a0, a0, 1),
        op(0, 4, a1, a1, a0),
        add(a2, a2, a1),
        jal(zero, -12),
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
        // 0x60: the handler moves the deadline on and returns
        addi(a5, a5, 1),
        ld(t2, s0, 0),
        addi(t2, t2, 41),
        sd_at(t2, s0, 0),
        add(a4, a0, zero),
        mret,
    };
    expect_tiers_agree(loads(program), 2000);
    const u64 slices[] = {1000, 999, 1};
    expect_tiers_agree(loads(program), 2000, slices);
    for (const MachineConfig& config : policies()) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of(program));
        machine.run(2000);
        EXPECT_GT(machine.hart(0).x[a5], 40u);
    }
}

// VER-TIER-001, BEH-FP-001, IMP-JIT-013: floating-point loads, stores and
// arithmetic, with NaNs and with a register that does not hold a boxed
// single, in the default rounding mode and another.
TEST(Jit, FloatingPointMatchesTheInterpreter) {
    std::vector<u32> program = {
        lui(t1, 2),
        csrrs(zero, mym::csr::mstatus, t1),
        auipc(s0, 0),
        addi(s0, s0, 0x200 - 8),
        li(s2, 0),
        // loop: over pairs of the table's doubles and singles
        slli(t0, s2, 3),
        add(t0, t0, s0),
        load_fp(3, 1, t0, 0),  // fld f1
        load_fp(3, 2, t0, 8),  // fld f2
        load_fp(2, 3, t0, 0),  // flw f3
        load_fp(2, 4, t0, 12), // flw f4
    };
    for (const u32 funct7 : {0x01u, 0x05u, 0x09u, 0x0du}) { // fadd.d, fsub.d, fmul.d, fdiv.d
        program.push_back(op_fp(funct7, 7, 5, 1, 2));
        program.push_back(store_fp(3, 5, s0, 0x100));
        program.push_back(op_fp(funct7, 7, 1, 1, 1));
        program.push_back(op_fp(funct7, 1, 6, 2, 1)); // rounding towards zero
    }
    for (const u32 funct7 : {0x00u, 0x04u, 0x08u, 0x0cu}) { // the singles
        program.push_back(op_fp(funct7, 7, 7, 3, 4));
        program.push_back(store_fp(2, 7, s0, 0x108));
        program.push_back(op_fp(funct7, 7, 8, 1, 3)); // f1 holds a double: not boxed
        program.push_back(op_fp(funct7, 7, 3, 3, 3));
    }
    program.push_back(csrr(a3, mym::csr::fflags));
    program.push_back(op(0, 4, a4, a4, a3));
    program.push_back(addi(s2, s2, 1));
    program.push_back(li(t1, 10));
    program.push_back(blt(s2, t1, -(static_cast<mym::i64>(program.size()) - 5) * 4));
    program.push_back(csrrwi(zero, mym::csr::frm, 2));
    program.push_back(addi(s3, s3, 1));
    program.push_back(li(t1, 2));
    program.push_back(li(s2, 0));
    program.push_back(blt(s3, t1, -(static_cast<mym::i64>(program.size()) - 5) * 4));
    program.push_back(spin());
    ASSERT_LT(program.size(), 0x200u / 4);
    program.resize(0x200 / 4, nop());
    constexpr u64 values[] = {
        0x3ff0'0000'0000'0000, // 1.0
        0x4000'0000'0000'0000, // 2.0
        0x0000'0000'0000'0000, 0x8000'0000'0000'0000,
        0x7ff0'0000'0000'0000, // infinity
        0xfff0'0000'0000'0000,
        0x7ff8'0000'0000'0001, // a quiet NaN that is not the canonical one
        0x7ff4'0000'0000'0000, // a signalling NaN
        0x3ff0'0000'0000'0001,
        0x0000'0000'0000'0001, // subnormal
        0x7fef'ffff'ffff'ffff, // the largest finite
        0x3fb9'9999'9999'999a, // 0.1
    };
    for (const u64 value : values) {
        program.push_back(static_cast<u32>(value));
        program.push_back(static_cast<u32>(value >> 32));
    }
    expect_tiers_agree(loads(program), 2000);
    constexpr u64 slices[] = {1, 2, 3};
    expect_tiers_agree(loads(program), 300, slices);
}

// VER-TIER-001, BEH-ISA-002 (Zicfilp), ADR-0001: with landing pads enforced,
// an indirect jump that lands on one goes on and one that does not traps, in
// compiled code as in the interpreter.
TEST(Jit, LandingPadsMatchTheInterpreter) {
    const std::vector<u32> program = {
        auipc(t0, 0),
        addi(t0, t0, 0x60),
        csrw(mym::csr::mtvec, t0),
        li(t1, 0x400), // mseccfg.MLPE
        csrw(mym::csr::mseccfg, t1),
        auipc(s0, 0),
        addi(s0, s0, 0x40 - 20),
        // loop:
        jalr(ra, s0, 0),  // to a landing pad
        jalr(ra, s0, 12), // to something that is not one: traps
        addi(a1, a1, 1),
        jal(zero, -12),
        nop(),
        nop(),
        nop(),
        nop(),
        nop(),
        // 0x40:
        lpad(0),
        addi(a0, a0, 1),
        jalr(zero, ra, 0), // a return expects no landing pad
        addi(a2, a2, 1),   // 0x4c: not a landing pad
        jalr(zero, ra, 0),
        nop(),
        nop(),
        nop(),
        // 0x60: the handler goes back to where the jump came from
        addi(a5, a5, 1),
        csrw(mym::csr::mepc, ra),
        mret,
    };
    expect_tiers_agree(loads(program), 400);
    const u64 slices[] = {1};
    expect_tiers_agree(loads(program), 100, slices);
}

// VER-TIER-003, VER-TIER-001, VER-TIER-002, BEH-SEC-002: random programs,
// of valid and invalid instructions, with stores into their own code, jumps
// into the middle of instructions and traps throughout, do the same under
// every tier policy.
TEST(Jit, RandomProgramsMatchTheInterpreter) {
    for (u64 seed = 1; seed <= 10; ++seed) {
        mymtest::RandomSource random(seed);
        std::vector<u8> choices(4096);
        for (u8& byte : choices) {
            byte = static_cast<u8>(random.next() >> 56);
        }
        const std::vector<u8> code = mymtest::random_code(choices, 160);
        const auto prepare = [&](Machine& machine) {
            mymtest::load_random_program(machine, code, seed);
        };
        SCOPED_TRACE("seed " + std::to_string(seed));
        expect_tiers_agree(prepare, 1000);
        if (::testing::Test::HasFailure()) {
            break;
        }
    }
}

// IMP-JIT-024, VER-TIER-001: a code cache too small for the program is
// discarded and refilled, as often as it takes, and nothing changes.
TEST(Jit, AFullCodeCacheIsDiscarded) {
    if (!mym::has_jit()) {
        GTEST_SKIP() << "no JIT backend for this host";
    }
    // Many small routines, called in turn, over and over.
    std::vector<u32> program = {li(s2, 0)};
    constexpr int routines = 48;
    for (int index = 0; index < routines; ++index) {
        program.push_back(jal(ra, mym::i64{4} * (routines - index + 2 + index * 4)));
    }
    program.push_back(addi(s2, s2, 1));
    program.push_back(jal(zero, mym::i64{-4} * (routines + 1)));
    for (int index = 0; index < routines; ++index) {
        program.push_back(addi(a0, a0, index));
        program.push_back(op(0, 4, a1, a1, a0));
        program.push_back(slli(a2, a1, 3));
        program.push_back(jalr(zero, ra, 0));
    }
    constexpr u64 slices[] = {397, 1, 601};
    expect_tiers_agree(loads(program), 1'200, slices, 16);

    MachineConfig config = mymtest::small_config();
    config.tier_policy = TierPolicy::jit_forced;
    config.jit_cache_kib = 16;
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of(program));
    machine.run(300);
    EXPECT_GT(machine.jit()->discards(), 2u) << "the cache never filled";
}

// INT-RUN-002, IMP-JIT-021, IMP-THR-003: a stop request ends a slice that is
// running compiled code, which checks for one at every block.
TEST(Jit, AStopRequestEndsCompiledCode) {
    if (!mym::has_jit()) {
        GTEST_SKIP() << "no JIT backend for this host";
    }
    MachineConfig config = mymtest::small_config();
    config.tier_policy = TierPolicy::jit_forced;
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of({addi(a0, a0, 1), jal(zero, -4)}));
    std::thread stopper([&machine] {
        // Until compiled code is running; the request itself is what is
        // tested, and it is honoured whenever it comes.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        machine.request_stop();
    });
    const mym::RunResult result = machine.run(u64{1} << 50);
    stopper.join();
    EXPECT_EQ(result.reason, mym::StopReason::stop_requested);
    EXPECT_GT(machine.hart(0).x[a0], 0u);
}

// IMP-JIT-003, IMP-JIT-020, IMP-JIT-002: under `auto` a region is compiled
// on another thread once execution has arrived at it often enough, and the
// hart goes on in the interpreter until it is ready.
TEST(Jit, HotCodeIsCompiledInTheBackground) {
    if (!mym::has_jit()) {
        GTEST_SKIP() << "no JIT backend for this host";
    }
    MachineConfig config = mymtest::small_config();
    config.tier_policy = TierPolicy::automatic;
    config.jit_threshold = 4;
    config.jit_threads = 2;
    config.instructions_per_tick = 1;
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of({addi(a0, a0, 1), jal(zero, -4)}));
    machine.run(4);
    EXPECT_EQ(machine.jit()->published(), 0u) << "compiled before it was hot";
    // The slices are short, so that the hart is never long in the
    // interpreter without looking for what has been compiled.
    for (int slice = 0; slice < 5000 && machine.jit()->published() == 0; ++slice) {
        machine.run(100);
        std::this_thread::yield();
    }
    EXPECT_EQ(machine.jit()->published(), 1u);
    const u64 before = machine.hart(0).x[a0];
    machine.run(1000);
    EXPECT_EQ(machine.hart(0).x[a0], before + 500);
}

// IMP-JIT-004, VER-TIER-001: an indirect jump finds the compiled code of its
// target, whichever of several targets it is, without anything being
// compiled again; and where there is none the hart goes on all the same.
TEST(Jit, IndirectJumpsFindCompiledCode) {
    std::vector<u32> program = {
        auipc(s0, 0),
        addi(s0, s0, 0x80),
        // loop: calls one of four routines, sixteen bytes apart, in turn
        op_imm(3, 7, t1, s2), // andi t1, s2, 3
        slli(t1, t1, 4),
        add(t2, s0, t1),
        jalr(ra, t2, 0),
        addi(s2, s2, 1),
        jal(zero, -20),
    };
    program.resize(0x80 / 4, nop());
    for (int routine = 0; routine < 4; ++routine) {
        program.push_back(addi(a0, a0, mym::i64{1} << (3 * routine)));
        program.push_back(jalr(zero, ra, 0));
        program.push_back(nop());
        program.push_back(nop());
    }
    expect_tiers_agree(loads(program), 800);
    if (!mym::has_jit()) {
        return;
    }
    MachineConfig config = mymtest::small_config();
    config.instructions_per_tick = 1;
    config.tier_policy = TierPolicy::jit_forced;
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of(program));
    // Twice, since where a slice ends is itself somewhere to start from.
    machine.run(2 + 8 * 20);
    machine.run(u64{8} * 20);
    const u64 compiled = machine.jit()->published();
    EXPECT_EQ(machine.hart(0).x[a0], 10u * (1 + 8 + 64 + 512));
    machine.run(u64{8} * 400);
    EXPECT_EQ(machine.jit()->published(), compiled) << "something was compiled a second time";
    EXPECT_EQ(machine.hart(0).x[a0], 110u * (1 + 8 + 64 + 512));
}

// IMP-JIT-014, IMP-JIT-015, BEH-ATOM-001, BEH-ATOM-002, BEH-ATOM-003,
// VER-TIER-001: the
// atomic instructions do in compiled code what they do in the interpreter,
// which executes them for it: a store-conditional succeeds once after its
// load-reserved and not again, and the AMOs read, change and write.
TEST(Jit, AtomicsMatchTheInterpreter) {
    const std::vector<u32> program = {
        auipc(s0, 0),
        addi(s0, s0, 0x100),
        li(a1, 3),
        li(a5, 60),
        // loop:
        amo(0x02, 3, a0, s0, 0), // lr.d a0, (s0)
        addi(a0, a0, 1),
        amo(0x03, 3, a2, s0, a0), // sc.d a2, a0, (s0): succeeds
        amo(0x03, 3, a3, s0, a0), // sc.d a3, a0, (s0): no reservation
        add(s2, s2, a2),
        add(s3, s3, a3),
        amo(0x00, 2, a4, s0, a1), // amoadd.w a4, a1, (s0)
        amo(0x01, 3, t1, s0, a4), // amoswap.d t1, a4, (s0)
        amo(0x1c, 3, t2, s0, a1), // amomaxu.d t2, a1, (s0)
        addi(s4, s4, 1),
        blt(s4, a5, -40),
        spin(),
    };
    expect_tiers_agree(loads(program), 800);
    const u64 slices[] = {1, 2};
    expect_tiers_agree(loads(program), 150, slices);
    for (const MachineConfig& config : policies()) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of(program));
        machine.run(800);
        EXPECT_EQ(machine.hart(0).x[s2], 0u) << "every first store-conditional succeeded";
        EXPECT_EQ(machine.hart(0).x[s3], 60u) << "and every second one failed";
        u8 bytes[8];
        machine.read_memory(ram_base + 0x100, bytes);
        // Each turn leaves one more than it found, and never less than 3.
        EXPECT_EQ(mym::load_le<u64>(bytes), 62u);
    }
}

#if defined(__linux__)
// INT-C-003: the threads the library compiles on do not outlive the machine.
// On Linux the host says how many threads the process has.
TEST(Jit, CompilationThreadsEndWithTheMachine) {
    if (!mym::has_jit()) {
        GTEST_SKIP() << "no JIT backend for this host";
    }
    const auto threads = [] {
        std::ifstream status("/proc/self/status");
        for (std::string line; std::getline(status, line);) {
            if (line.rfind("Threads:", 0) == 0) {
                return std::stoi(line.substr(8));
            }
        }
        return -1;
    };
    const int before = threads();
    {
        MachineConfig config = mymtest::small_config();
        config.tier_policy = TierPolicy::automatic;
        config.jit_threshold = 1;
        config.jit_threads = 3;
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({addi(a0, a0, 1), jal(zero, -4)}));
        machine.run(10);
        EXPECT_EQ(threads(), before + 3);
    }
    EXPECT_EQ(threads(), before);
}
#endif

// BEH-RUN-003, IMP-JIT-024: a reset discards what was compiled, since the
// memory it was compiled from is replaced.
TEST(Jit, ResetDiscardsCompiledCode) {
    for (const MachineConfig& config : policies()) {
        Machine machine(config);
        machine.load_raw(ram_base, bytes_of({addi(a0, a0, 1), jal(zero, -4)}));
        machine.run(100);
        machine.reset();
        EXPECT_EQ(machine.hart(0).x[a0], 0u);
        machine.run(100);
        EXPECT_EQ(machine.hart(0).x[a0], 50u);
    }
}

// --- The host's executable memory --------------------------------------------

// IMP-JIT-025: what is written to executable memory is there, and on Linux,
// where the host says how every page is mapped, none is writable and
// executable at once, with a JIT at work.
TEST(Jit, NoPageIsWritableAndExecutable) {
    mym::host::ExecutableMemory memory(100'000);
    EXPECT_GE(memory.size(), 100'000u);
    const u8 bytes[] = {1, 2, 3, 4, 5};
    memory.write(70'000, bytes, sizeof(bytes));
    EXPECT_EQ(std::memcmp(memory.data() + 70'000, bytes, sizeof(bytes)), 0);

#if defined(__linux__)
    MachineConfig config = mymtest::small_config();
    if (mym::has_jit()) {
        config.tier_policy = TierPolicy::jit_forced;
    }
    Machine machine(config);
    machine.load_raw(ram_base, bytes_of({addi(a0, a0, 1), jal(zero, -4)}));
    machine.run(100);
    std::ifstream maps("/proc/self/maps");
    for (std::string line; std::getline(maps, line);) {
        const std::size_t permissions = line.find(' ');
        ASSERT_NE(permissions, std::string::npos);
        EXPECT_FALSE(line.compare(permissions + 1, 3, "rwx") == 0) << line;
    }
#endif
}

// --- The front end and the optimiser -----------------------------------------

namespace {

mym::jit::Region region_of(const std::vector<u32>& words, u32 entry = 0, u32 context = 3) {
    std::vector<u8> page(mym::platform::page_size, 0);
    const std::vector<u8> bytes = bytes_of(words);
    std::copy(bytes.begin(), bytes.end(), page.begin());
    mym::jit::Region region;
    mym::jit::Features features;
    features.floating_point = true;
    EXPECT_TRUE(mym::jit::build_region(page.data(), ram_base, entry, context, features, region));
    return region;
}

} // namespace

// IMP-JIT-001, IMP-JIT-010: a region is the code reachable from its entry
// point by direct branches: it follows both ways of a branch, stops at an
// indirect jump, and does not hold what nothing reaches.
TEST(Jit, ARegionIsWhatDirectBranchesReach) {
    const mym::jit::Region region = region_of({
        addi(a0, a0, 1),
        beq(a0, a1, 12), // to 16
        addi(a0, a0, 2),
        jalr(zero, ra, 0),
        addi(a0, a0, 3), // 16
        jal(zero, -20),  // back to 0
        addi(a0, a0, 4), // nothing reaches this
    });
    ASSERT_EQ(region.blocks.size(), 3u);
    EXPECT_EQ(region.instructions, 6u);
    EXPECT_EQ(region.entry, 0u);
    EXPECT_EQ(region.blocks[0].start, 0u);
    EXPECT_EQ(region.blocks[0].count, 2u);
    EXPECT_EQ(region.blocks[1].start, 8u);
    EXPECT_EQ(region.blocks[2].start, 16u);
    const mym::jit::Insn& branch = region.blocks[0].insns.back();
    EXPECT_EQ(branch.op, mym::jit::IrOp::branch);
    EXPECT_EQ(branch.taken.block, 2);
    EXPECT_EQ(branch.next.block, 1);
    EXPECT_EQ(region.blocks[1].insns.back().op, mym::jit::IrOp::jump_indirect);
    const mym::jit::Insn& back = region.blocks[2].insns.back();
    EXPECT_EQ(back.op, mym::jit::IrOp::jump);
    EXPECT_EQ(back.next.block, 0);
    EXPECT_TRUE(region.blocks[0].in_loop);
    // What it was made from: 24 bytes, and not the instruction after them.
    EXPECT_EQ(region.coverage[0], (u64{1} << 12) - 1);
}

// IMP-JIT-001, IMP-JIT-007, BEH-SEC-001: a region stays inside its page. A branch out of
// it is a way out of the region, the last instruction the interpreter would
// fetch without its slow path is the last it holds, and an entry point
// beyond that is not compiled at all.
TEST(Jit, ARegionStaysInItsPage) {
    std::vector<u32> words(1024, nop());
    words[0] = beq(a0, a1, -4096);
    words[1] = jal(zero, 4088 - 4);
    const mym::jit::Region region = region_of(words);
    const mym::jit::Insn& branch = region.blocks[0].insns.back();
    EXPECT_EQ(branch.taken.block, -1);
    EXPECT_EQ(branch.taken.pc, ram_base - 4096);
    // From 4088: two instructions, and then out to the next page.
    const mym::jit::Block& last = region.blocks.back();
    EXPECT_EQ(last.start, 4088u);
    EXPECT_EQ(last.count, 2u);
    EXPECT_EQ(last.insns.back().next.block, -1);
    EXPECT_EQ(last.insns.back().next.pc, ram_base + 4096);

    std::vector<u8> page(mym::platform::page_size, 0);
    mym::jit::Region none;
    const mym::jit::Features features;
    EXPECT_FALSE(mym::jit::build_region(page.data(), ram_base, 4094, 3, features, none));
    EXPECT_FALSE(mym::jit::build_region(page.data(), ram_base, 4096, 3, features, none));
    EXPECT_FALSE(mym::jit::build_region(page.data(), ram_base, 3, 3, features, none));
}

// IMP-JIT-001: a region has a limit on its size, and what lies beyond it is
// reached by leaving the region.
TEST(Jit, ARegionHasALimit) {
    const std::vector<u32> words(1024, addi(a0, a0, 1));
    const mym::jit::Region region = region_of(words);
    EXPECT_EQ(region.instructions, mym::jit::max_region_instructions);
    ASSERT_EQ(region.blocks.size(), 1u);
    const mym::jit::Insn& last = region.blocks[0].insns.back();
    EXPECT_EQ(last.next.block, -1);
    EXPECT_EQ(last.next.pc, ram_base + u64{4} * mym::jit::max_region_instructions);
}

// VER-FUZZ-001, BEH-SEC-001: the front end makes a region, or none, of any
// bytes at all, from any entry point.
TEST(Jit, TheFrontEndTakesAnyBytes) {
    mymtest::RandomSource random(7);
    std::vector<u8> page(mym::platform::page_size);
    mym::jit::Features features;
    features.floating_point = true;
    for (int round = 0; round < 40; ++round) {
        for (u8& byte : page) {
            byte = static_cast<u8>(random.next() >> 56);
        }
        mym::jit::Region region;
        const u32 entry = random.below(4200);
        if (mym::jit::build_region(page.data(), ram_base, entry, random.below(128), features,
                                   region)) {
            mym::jit::optimize(region);
            mym::jit::allocate_registers(region, 10);
            EXPECT_LE(region.instructions, mym::jit::max_region_instructions);
            for (const mym::jit::Block& block : region.blocks) {
                EXPECT_FALSE(block.insns.empty());
                for (const mym::jit::Target& to :
                     {block.insns.back().taken, block.insns.back().next}) {
                    EXPECT_LT(to.block, static_cast<mym::i32>(region.blocks.size()));
                }
            }
        }
    }
}

// IMP-JIT-010: constants are folded on the IR: an address built by lui and
// addi is one constant, an operation on it another, and a register that is
// its own copy is nothing.
TEST(Jit, ConstantsAreFolded) {
    mym::jit::Region region = region_of({
        lui(a0, 0x12345),
        addi(a0, a0, 0x678),
        slli(a1, a0, 4),
        add(a2, a1, a3), // a3 is not known: stays an addition, of a constant
        addi(a4, a4, 0),
        jalr(zero, ra, 0),
    });
    mym::jit::optimize(region);
    const std::vector<mym::jit::Insn>& insns = region.blocks[0].insns;
    EXPECT_EQ(insns[1].op, mym::jit::IrOp::set);
    EXPECT_EQ(insns[1].imm, 0x12345678);
    EXPECT_EQ(insns[2].op, mym::jit::IrOp::set);
    EXPECT_EQ(insns[2].imm, 0x123456780);
    EXPECT_EQ(insns[3].op, mym::jit::IrOp::add);
    EXPECT_TRUE(insns[3].b_is_imm);
    EXPECT_EQ(insns[3].a, a3);
    EXPECT_EQ(insns[3].imm, 0x123456780);
    EXPECT_EQ(insns[4].op, mym::jit::IrOp::nop);
}

// IMP-JIT-011: the registers a region uses most are the ones it holds in
// host registers, as many as the backend has, and those it writes are the
// ones written back.
TEST(Jit, TheBusiestRegistersAreAllocated) {
    mym::jit::Region region = region_of({
        add(a0, a0, a1),
        add(a0, a0, a1),
        add(a0, a0, a2),
        sd(a3, a1, 0),
        jal(zero, -16),
    });
    mym::jit::allocate_registers(region, 2);
    EXPECT_EQ(region.allocated, (1u << a0) | (1u << a1));
    EXPECT_EQ(region.dirty, 1u << a0);
    EXPECT_EQ(region.host[a0], 0);
    EXPECT_EQ(region.host[a1], 1);
    EXPECT_EQ(region.host[a2], -1);
    mym::jit::allocate_registers(region, 0);
    EXPECT_EQ(region.allocated, 0u);
}
