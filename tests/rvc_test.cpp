// The compressed-instruction expander.

#include "core/rvc.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

using namespace rv;
using mym::expand_compressed;
using mym::u16;
using mym::u32;

namespace {

u32 store_fp(u32 rs2, u32 rs1, mym::i64 offset) {
    return mym::encode::s_type(imm(offset), rs2, rs1, 3, mym::opcode::store_fp);
}

} // namespace

// Encodings taken from an assembler's output.
TEST(Compressed, ExpandsToTheEquivalentInstruction) {
    struct Case {
        u16 compressed;
        u32 expanded;
        const char* name;
    };
    const Case cases[] = {
        {0x0001, nop(), "c.nop"},
        {0x4515, li(a0, 5), "c.li a0, 5"},
        {0x557d, li(a0, -1), "c.li a0, -1"},
        {0x0505, addi(a0, a0, 1), "c.addi a0, 1"},
        {0x85aa, add(a1, zero, a0), "c.mv a1, a0"},
        {0x95aa, add(a1, a1, a0), "c.add a1, a0"},
        {0x8082, jalr(zero, ra, 0), "c.jr ra"},
        {0x9502, jalr(ra, a0, 0), "c.jalr a0"},
        {0x9002, rv::ebreak, "c.ebreak"},
        {0x1141, addi(sp, sp, -16), "c.addi16sp sp, -16"},
        {0x0800, addi(s0, sp, 16), "c.addi4spn s0, sp, 16"},
        {0xe406, sd(ra, sp, 8), "c.sdsp ra, 8(sp)"},
        {0x60a2, ld(ra, sp, 8), "c.ldsp ra, 8(sp)"},
        {0x4108, load(2, a0, a0, 0), "c.lw a0, 0(a0)"},
        {0xe11c, sd(a5, a0, 0), "c.sd a5, 0(a0)"},
        {0x6785, lui(a5, 1), "c.lui a5, 1"},
        {0x050a, slli(a0, a0, 2), "c.slli a0, 2"},
        {0x8d0d, op(0x20, 0, a0, a0, a1), "c.sub a0, a1"},
        {0x9d2d, op32(0x00, 0, a0, a0, a1), "c.addw a0, a1"},
        {0x2505, mym::encode::i_type(1, a0, 0, a0, mym::opcode::op_imm_32), "c.addiw a0, 1"},
        {0xa001, jal(zero, 0), "c.j ."},
        {0xc111, beq(a0, zero, 4), "c.beqz a0, .+4"},
        {0xfd7d, bne(a0, zero, -2), "c.bnez a0, .-2"},
        {0xa422, store_fp(8, sp, 8), "c.fsdsp fs0, 8(sp)"},
    };
    for (const Case& c : cases) {
        EXPECT_EQ(expand_compressed(c.compressed), c.expanded) << c.name;
    }
}

// BEH-ISA-004: reserved compressed encodings are illegal.
TEST(Compressed, RejectsReservedEncodings) {
    const u16 reserved[] = {
        0x0000, // defined illegal
        0x0004, // c.addi4spn with a zero immediate
        0x2001, // c.addiw with rd = x0
        0x6101, // c.addi16sp with a zero immediate
        0x6501, // c.lui with a zero immediate
        0x8002, // c.jr x0
        0x4002, // c.lwsp with rd = x0
        0x6002, // c.ldsp with rd = x0
        0x9c41, // reserved in the c.subw group
        0x8000, // Zcb: not implemented yet
    };
    for (const u16 encoding : reserved) {
        EXPECT_EQ(expand_compressed(encoding), 0u) << std::hex << encoding;
    }
}

TEST(Compressed, TableAgreesWithTheExpander) {
    const u32* const table = mym::compressed_table();
    for (u32 pattern = 0; pattern < 0x10000; ++pattern) {
        ASSERT_EQ(table[pattern], expand_compressed(static_cast<u16>(pattern)));
        if ((pattern & 3) == 3) {
            ASSERT_EQ(table[pattern], 0u);
        }
    }
}
