// The instruction decoder (IMP-SEAM-003): the one place that says which
// instruction a word is, for both tiers.

#include "core/decode.hpp"
#include "core/rvc.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

#include <random>

using mym::classify;
using mym::classify_reference;
using mym::decode;
using mym::Decoded;
using mym::info;
using mym::Op;
using mym::u32;

namespace {

/// Every instruction, in turn.
template <typename Visit>
void for_each_op(Visit visit) {
    for (std::size_t index = 1; index < mym::op_count; ++index) {
        visit(static_cast<Op>(index));
    }
}

std::string describe(u32 word) {
    char text[32];
    std::snprintf(text, sizeof text, "word %08x", static_cast<unsigned>(word));
    return text;
}

} // namespace

// The table is the definition of the instruction set, so it must be one: no
// word may be two instructions.
TEST(Decode, NoTwoInstructionsShareAnEncoding) {
    for_each_op([](Op first) {
        for_each_op([first](Op second) {
            if (first >= second) {
                return;
            }
            const u32 both = info(first).mask & info(second).mask;
            EXPECT_NE((info(first).match ^ info(second).match) & both, 0u)
                << info(first).name << " and " << info(second).name;
        });
    });
}

TEST(Decode, EveryInstructionIsItsOwnMatch) {
    for_each_op([](Op op) {
        EXPECT_EQ(info(op).match & ~info(op).mask, 0u) << info(op).name;
        EXPECT_EQ(classify(info(op).match), op) << info(op).name;
    });
}

// The tables are a faster way to the answer the table of instructions gives.
// They are compared on every instruction with its other bits at random, on
// every instruction with one of its fixed bits wrong, and on words at random.
TEST(Decode, TablesAgreeWithTheReference) {
    std::mt19937 random(20261230); // NOLINT: a fixed seed, so that a failure repeats
    for_each_op([&random](Op op) {
        const u32 mask = info(op).mask;
        const u32 match = info(op).match;
        for (int repeat = 0; repeat < 64; ++repeat) {
            const u32 word = match | (static_cast<u32>(random()) & ~mask);
            ASSERT_EQ(classify(word), classify_reference(word)) << describe(word);
        }
        for (u32 bit = 0; bit < 32; ++bit) {
            const u32 word = (match | (static_cast<u32>(random()) & ~mask)) ^ (u32{1} << bit);
            ASSERT_EQ(classify(word), classify_reference(word)) << describe(word);
        }
    });
    for (int repeat = 0; repeat < 20000; ++repeat) {
        const u32 word = static_cast<u32>(random());
        ASSERT_EQ(classify(word), classify_reference(word)) << describe(word);
    }
}

// A compressed instruction stands for a 32-bit one, so whatever it expands
// to must be an instruction.
TEST(Decode, EveryCompressedExpansionIsAnInstruction) {
    for (u32 pattern = 0; pattern < 0x10000; ++pattern) {
        const u32 expanded = mym::expand_compressed(static_cast<mym::u16>(pattern));
        if (expanded != 0) {
            ASSERT_NE(classify(expanded), Op::illegal) << describe(pattern);
        }
    }
}

TEST(Decode, RefusesWhatMasksCannotExpress) {
    using namespace rv;
    // fadd.d with each rounding mode: 5 and 6 are reserved.
    for (u32 mode = 0; mode < 8; ++mode) {
        const Op expected = mode == 5 || mode == 6 ? Op::illegal : Op::fadd_d;
        EXPECT_EQ(classify(op_fp(0x01, mode, 1, 2, 3)), expected) << mode;
        EXPECT_EQ(classify_reference(op_fp(0x01, mode, 1, 2, 3)), expected) << mode;
    }
    // aes64ks1i takes round numbers 0 to 10.
    for (u32 round = 0; round < 16; ++round) {
        const u32 word = op_imm(0x310 | round, 1, a0, a1);
        EXPECT_EQ(classify(word), round <= 10 ? Op::aes64ks1i : Op::illegal) << round;
    }
    // Encodings that fix a register field.
    EXPECT_EQ(classify(ecall), Op::ecall);
    EXPECT_EQ(classify(ecall | (1u << 7)), Op::illegal);
    EXPECT_EQ(classify(sfence_vma | (a0 << 15) | (a1 << 20)), Op::sfence_vma);
    EXPECT_EQ(classify(sfence_vma | (1u << 7)), Op::illegal);
    EXPECT_EQ(classify(cbo(4, a0)), Op::cbo_zero);
    EXPECT_EQ(classify(cbo(4, a0) | (1u << 7)), Op::illegal);
    // Not an instruction at all: all zeroes, all ones, and a compressed word.
    EXPECT_EQ(classify(0), Op::illegal);
    EXPECT_EQ(classify(0xffff'ffffu), Op::illegal);
    EXPECT_EQ(classify(0x0000'4501u), Op::illegal);
}

TEST(Decode, ExtractsTheOperandsOfEachFormat) {
    using namespace rv;
    const auto expect = [](u32 word, const Decoded& expected) {
        EXPECT_EQ(decode(word), expected) << describe(word);
    };
    expect(add(a0, a1, a2), {Op::add, 10, 11, 12, 0, 0, 0});
    expect(op_imm(0x600, 1, a0, a1), {Op::clz, 10, 11, 0, 0, 0, 0});
    expect(addi(a0, a1, -5), {Op::addi, 10, 11, 0, 0, 0, -5});
    expect(slli(a0, a1, 63), {Op::slli, 10, 11, 0, 0, 0, 63});
    expect(mym::encode::i_type(31, a1, 1, a0, mym::opcode::op_imm_32),
           {Op::slliw, 10, 11, 0, 0, 0, 31});
    expect(sd(a2, a1, -8), {Op::sd, 0, 11, 12, 0, 0, -8});
    expect(beq(a1, a2, -4096), {Op::beq, 0, 11, 12, 0, 0, -4096});
    expect(beq(a1, a2, 4094), {Op::beq, 0, 11, 12, 0, 0, 4094});
    expect(lui(a0, 0x80000), {Op::lui, 10, 0, 0, 0, 0, -0x8000'0000LL});
    expect(jal(ra, -1048576), {Op::jal, 1, 0, 0, 0, 0, -1048576});
    expect(jal(ra, 1048574), {Op::jal, 1, 0, 0, 0, 0, 1048574});
    expect(csrrw(a0, 0x7c0, a1), {Op::csrrw, 10, 11, 0, 0, 0, 0x7c0});
    // The rs1 field of an immediate CSR instruction is its operand.
    expect(csrrwi(a0, 0xfff, 31), {Op::csrrwi, 10, 31, 0, 0, 0, 0xfff});
    expect(op_fp(0x01, 7, 1, 2, 3), {Op::fadd_d, 1, 2, 3, 0, 7, 0});
    expect(op_fp(0x2d, 1, 1, 2, 0), {Op::fsqrt_d, 1, 2, 0, 0, 1, 0});
    expect(mym::encode::r_type((4u << 2) | 1, 3, 2, 2, 1, mym::opcode::madd),
           {Op::fmadd_d, 1, 2, 3, 4, 2, 0});
    expect(op_imm(0x31a, 1, a0, a1), {Op::aes64ks1i, 10, 11, 0, 0, 0, 10});
    expect(op_fp(0x79, 0, 1, 30, 1), {Op::fli_d, 1, 0, 0, 0, 0, 30});
    expect(ecall, {Op::ecall, 0, 0, 0, 0, 0, 0});
    expect(0xffff'ffffu, Decoded{});
}
