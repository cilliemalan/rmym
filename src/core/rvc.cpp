#include "core/rvc.hpp"

#include <memory>

#include "core/encoding.hpp"

namespace mym {

namespace {

using namespace encode;

constexpr u32 sp = 2;

/// Bits [high:low] of `value`.
constexpr u32 field(u32 value, unsigned high, unsigned low) noexcept {
    return (value >> low) & ((u32{1} << (high - low + 1)) - 1);
}

constexpr u32 sign_extend(u32 value, unsigned width) noexcept {
    return static_cast<u32>(sext(value, width));
}

u32 expand_quadrant0(u32 c) noexcept {
    const u32 rd = 8 + field(c, 4, 2);
    const u32 rs1 = 8 + field(c, 9, 7);
    // Offsets shared by the double-word and word forms.
    const u32 offset_d = (field(c, 12, 10) << 3) | (field(c, 6, 5) << 6);
    const u32 offset_w = (field(c, 12, 10) << 3) | (field(c, 6, 6) << 2) | (field(c, 5, 5) << 6);
    switch (field(c, 15, 13)) {
    case 0: { // c.addi4spn
        const u32 imm = (field(c, 12, 11) << 4) | (field(c, 10, 7) << 6) | (field(c, 6, 6) << 2) |
                        (field(c, 5, 5) << 3);
        return imm == 0 ? 0 : i_type(imm, sp, 0, rd, opcode::op_imm);
    }
    case 1: // c.fld
        return i_type(offset_d, rs1, 3, rd, opcode::load_fp);
    case 2: // c.lw
        return i_type(offset_w, rs1, 2, rd, opcode::load);
    case 3: // c.ld
        return i_type(offset_d, rs1, 3, rd, opcode::load);
    case 5: // c.fsd
        return s_type(offset_d, rd, rs1, 3, opcode::store_fp);
    case 6: // c.sw
        return s_type(offset_w, rd, rs1, 2, opcode::store);
    case 7: // c.sd
        return s_type(offset_d, rd, rs1, 3, opcode::store);
    default: { // 4: Zcb
        const u32 offset_b = (field(c, 5, 5) << 1) | field(c, 6, 6);
        const u32 offset_h = field(c, 5, 5) << 1;
        switch (field(c, 12, 10)) {
        case 0: // c.lbu
            return i_type(offset_b, rs1, 4, rd, opcode::load);
        case 1: // c.lhu, c.lh
            return i_type(offset_h, rs1, field(c, 6, 6) == 0 ? 5 : 1, rd, opcode::load);
        case 2: // c.sb
            return s_type(offset_b, rd, rs1, 0, opcode::store);
        case 3: // c.sh
            return field(c, 6, 6) == 0 ? s_type(offset_h, rd, rs1, 1, opcode::store) : 0;
        default:
            return 0;
        }
    }
    }
}

u32 expand_quadrant1(u32 c) noexcept {
    const u32 rd = field(c, 11, 7);
    const u32 imm6 = sign_extend((field(c, 12, 12) << 5) | field(c, 6, 2), 6);
    switch (field(c, 15, 13)) {
    case 0: // c.addi, c.nop
        return i_type(imm6, rd, 0, rd, opcode::op_imm);
    case 1: // c.addiw
        return rd == 0 ? 0 : i_type(imm6, rd, 0, rd, opcode::op_imm_32);
    case 2: // c.li
        return i_type(imm6, 0, 0, rd, opcode::op_imm);
    case 3: {
        if (imm6 == 0) {
            // Zcmop: c.mop.n, for odd registers up to x15, does nothing.
            return (rd & 1) != 0 && rd < 16 ? i_type(0, 0, 0, 0, opcode::op_imm) : 0;
        }
        if (rd == sp) { // c.addi16sp
            const u32 imm = sign_extend((field(c, 12, 12) << 9) | (field(c, 6, 6) << 4) |
                                            (field(c, 5, 5) << 6) | (field(c, 4, 3) << 7) |
                                            (field(c, 2, 2) << 5),
                                        10);
            return i_type(imm, sp, 0, sp, opcode::op_imm);
        }
        return u_type(imm6 << 12, rd, opcode::lui); // c.lui
    }
    case 4: {
        const u32 rd_prime = 8 + field(c, 9, 7);
        const u32 rs2_prime = 8 + field(c, 4, 2);
        const u32 shamt = (field(c, 12, 12) << 5) | field(c, 6, 2);
        switch (field(c, 11, 10)) {
        case 0: // c.srli
            return i_type(shamt, rd_prime, 5, rd_prime, opcode::op_imm);
        case 1: // c.srai
            return i_type(0x400 | shamt, rd_prime, 5, rd_prime, opcode::op_imm);
        case 2: // c.andi
            return i_type(imm6, rd_prime, 7, rd_prime, opcode::op_imm);
        default:
            break;
        }
        if (field(c, 12, 12) == 0) {
            switch (field(c, 6, 5)) {
            case 0: // c.sub
                return r_type(0x20, rs2_prime, rd_prime, 0, rd_prime, opcode::op);
            case 1: // c.xor
                return r_type(0x00, rs2_prime, rd_prime, 4, rd_prime, opcode::op);
            case 2: // c.or
                return r_type(0x00, rs2_prime, rd_prime, 6, rd_prime, opcode::op);
            default: // c.and
                return r_type(0x00, rs2_prime, rd_prime, 7, rd_prime, opcode::op);
            }
        }
        switch (field(c, 6, 5)) {
        case 0: // c.subw
            return r_type(0x20, rs2_prime, rd_prime, 0, rd_prime, opcode::op_32);
        case 1: // c.addw
            return r_type(0x00, rs2_prime, rd_prime, 0, rd_prime, opcode::op_32);
        case 2: // c.mul (Zcb)
            return r_type(0x01, rs2_prime, rd_prime, 0, rd_prime, opcode::op);
        default: // Zcb, one operand
            switch (field(c, 4, 2)) {
            case 0: // c.zext.b
                return i_type(0xff, rd_prime, 7, rd_prime, opcode::op_imm);
            case 1: // c.sext.b
                return i_type(0x604, rd_prime, 1, rd_prime, opcode::op_imm);
            case 2: // c.zext.h
                return r_type(0x04, 0, rd_prime, 4, rd_prime, opcode::op_32);
            case 3: // c.sext.h
                return i_type(0x605, rd_prime, 1, rd_prime, opcode::op_imm);
            case 4: // c.zext.w
                return r_type(0x04, 0, rd_prime, 0, rd_prime, opcode::op_32);
            case 5: // c.not
                return i_type(0xfff, rd_prime, 4, rd_prime, opcode::op_imm);
            default:
                return 0;
            }
        }
    }
    case 5: { // c.j
        const u32 offset = sign_extend((field(c, 12, 12) << 11) | (field(c, 11, 11) << 4) |
                                           (field(c, 10, 9) << 8) | (field(c, 8, 8) << 10) |
                                           (field(c, 7, 7) << 6) | (field(c, 6, 6) << 7) |
                                           (field(c, 5, 3) << 1) | (field(c, 2, 2) << 5),
                                       12);
        return j_type(offset, 0, opcode::jal);
    }
    default: { // 6: c.beqz, 7: c.bnez
        const u32 rs1_prime = 8 + field(c, 9, 7);
        const u32 offset =
            sign_extend((field(c, 12, 12) << 8) | (field(c, 11, 10) << 3) | (field(c, 6, 5) << 6) |
                            (field(c, 4, 3) << 1) | (field(c, 2, 2) << 5),
                        9);
        const u32 funct3 = field(c, 15, 13) == 6 ? 0 : 1;
        return b_type(offset, 0, rs1_prime, funct3, opcode::branch);
    }
    }
}

u32 expand_quadrant2(u32 c) noexcept {
    const u32 rd = field(c, 11, 7);
    const u32 rs2 = field(c, 6, 2);
    const u32 load_offset_d =
        (field(c, 12, 12) << 5) | (field(c, 6, 5) << 3) | (field(c, 4, 2) << 6);
    const u32 load_offset_w =
        (field(c, 12, 12) << 5) | (field(c, 6, 4) << 2) | (field(c, 3, 2) << 6);
    const u32 store_offset_d = (field(c, 12, 10) << 3) | (field(c, 9, 7) << 6);
    const u32 store_offset_w = (field(c, 12, 9) << 2) | (field(c, 8, 7) << 6);
    switch (field(c, 15, 13)) {
    case 0: // c.slli
        return i_type((field(c, 12, 12) << 5) | rs2, rd, 1, rd, opcode::op_imm);
    case 1: // c.fldsp
        return i_type(load_offset_d, sp, 3, rd, opcode::load_fp);
    case 2: // c.lwsp
        return rd == 0 ? 0 : i_type(load_offset_w, sp, 2, rd, opcode::load);
    case 3: // c.ldsp
        return rd == 0 ? 0 : i_type(load_offset_d, sp, 3, rd, opcode::load);
    case 4:
        if (field(c, 12, 12) == 0) {
            if (rs2 == 0) { // c.jr
                return rd == 0 ? 0 : i_type(0, rd, 0, 0, opcode::jalr);
            }
            return r_type(0, rs2, 0, 0, rd, opcode::op); // c.mv
        }
        if (rs2 == 0) {
            if (rd == 0) { // c.ebreak
                return 0x00100073;
            }
            return i_type(0, rd, 0, 1, opcode::jalr); // c.jalr
        }
        return r_type(0, rs2, rd, 0, rd, opcode::op); // c.add
    case 5:                                           // c.fsdsp
        return s_type(store_offset_d, rs2, sp, 3, opcode::store_fp);
    case 6: // c.swsp
        return s_type(store_offset_w, rs2, sp, 2, opcode::store);
    default: // c.sdsp
        return s_type(store_offset_d, rs2, sp, 3, opcode::store);
    }
}

} // namespace

u32 expand_compressed(u16 instruction) noexcept {
    const u32 c = instruction;
    switch (c & 3) {
    case 0:
        return expand_quadrant0(c);
    case 1:
        return expand_quadrant1(c);
    case 2:
        return expand_quadrant2(c);
    default:
        return 0;
    }
}

const u32* compressed_table() {
    static const std::unique_ptr<const u32[]> table = [] {
        auto entries = std::make_unique<u32[]>(0x10000);
        for (u32 pattern = 0; pattern < 0x10000; ++pattern) {
            entries[pattern] = expand_compressed(static_cast<u16>(pattern));
        }
        return std::unique_ptr<const u32[]>(std::move(entries));
    }();
    return table.get();
}

} // namespace mym
