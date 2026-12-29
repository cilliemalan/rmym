#pragma once

#include "core/bits.hpp"

/// Builders for 32-bit RISC-V instruction words, one per instruction format.
/// Used to expand compressed instructions, and by tests to write guest code.
namespace mym::encode {

constexpr u32 r_type(u32 funct7, u32 rs2, u32 rs1, u32 funct3, u32 rd, u32 opcode) noexcept {
    return (funct7 << 25) | (rs2 << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | opcode;
}

constexpr u32 i_type(u32 imm, u32 rs1, u32 funct3, u32 rd, u32 opcode) noexcept {
    return ((imm & 0xfff) << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | opcode;
}

constexpr u32 s_type(u32 imm, u32 rs2, u32 rs1, u32 funct3, u32 opcode) noexcept {
    return (((imm >> 5) & 0x7f) << 25) | (rs2 << 20) | (rs1 << 15) | (funct3 << 12) |
           ((imm & 0x1f) << 7) | opcode;
}

constexpr u32 b_type(u32 imm, u32 rs2, u32 rs1, u32 funct3, u32 opcode) noexcept {
    return (((imm >> 12) & 1) << 31) | (((imm >> 5) & 0x3f) << 25) | (rs2 << 20) | (rs1 << 15) |
           (funct3 << 12) | (((imm >> 1) & 0xf) << 8) | (((imm >> 11) & 1) << 7) | opcode;
}

/// `imm` is the full immediate; its low 12 bits are dropped.
constexpr u32 u_type(u32 imm, u32 rd, u32 opcode) noexcept {
    return (imm & 0xfffff000u) | (rd << 7) | opcode;
}

constexpr u32 j_type(u32 imm, u32 rd, u32 opcode) noexcept {
    return (((imm >> 20) & 1) << 31) | (((imm >> 1) & 0x3ff) << 21) | (((imm >> 11) & 1) << 20) |
           (((imm >> 12) & 0xff) << 12) | (rd << 7) | opcode;
}

} // namespace mym::encode

/// Major opcodes of 32-bit instructions.
namespace mym::opcode {

inline constexpr u32 load = 0x03;
inline constexpr u32 load_fp = 0x07;
inline constexpr u32 misc_mem = 0x0f;
inline constexpr u32 op_imm = 0x13;
inline constexpr u32 auipc = 0x17;
inline constexpr u32 op_imm_32 = 0x1b;
inline constexpr u32 store = 0x23;
inline constexpr u32 store_fp = 0x27;
inline constexpr u32 amo = 0x2f;
inline constexpr u32 op = 0x33;
inline constexpr u32 lui = 0x37;
inline constexpr u32 op_32 = 0x3b;
inline constexpr u32 madd = 0x43;
inline constexpr u32 msub = 0x47;
inline constexpr u32 nmsub = 0x4b;
inline constexpr u32 nmadd = 0x4f;
inline constexpr u32 op_fp = 0x53;
inline constexpr u32 branch = 0x63;
inline constexpr u32 jalr = 0x67;
inline constexpr u32 jal = 0x6f;
inline constexpr u32 system = 0x73;

} // namespace mym::opcode
