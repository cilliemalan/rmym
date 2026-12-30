#pragma once

#include <array>
#include <string_view>

#include "core/bits.hpp"

/// The instruction decoder (IMP-SEAM-003): which instruction a 32-bit word is,
/// and what its operands are. Both tiers consume it, so that an encoding is
/// classified in one place only.
///
/// It decodes 32-bit instructions. A compressed instruction is expanded to
/// the 32-bit instruction it stands for first (rvc.hpp).
namespace mym {

/// How an instruction's operands are laid out in its 32 bits, and so which
/// fields of a Decoded it fills in.
enum class Format : u8 {
    /// No operands.
    none,
    /// rd, rs1, rs2.
    r,
    /// rd, rs1.
    unary,
    /// rd, rs1 and a 12-bit immediate.
    i,
    /// rd, rs1 and a 6-bit shift amount as the immediate.
    shift,
    /// rd, rs1 and a 5-bit shift amount as the immediate.
    shift_word,
    /// rs1, rs2 and a 12-bit immediate.
    s,
    /// rs1, rs2 and a 13-bit branch offset.
    b,
    /// rd and an immediate with its low 12 bits zero.
    u,
    /// rd and a 21-bit jump offset.
    j,
    /// rd, rs1 and a CSR address as the immediate.
    csr,
    /// rd and a CSR address as the immediate; `rs1` is not a register but the
    /// 5-bit operand itself.
    csr_immediate,
    /// rd, rs1, rs2 and a rounding mode.
    r_rounded,
    /// rd, rs1 and a rounding mode.
    unary_rounded,
    /// rd, rs1, rs2, rs3 and a rounding mode.
    r4_rounded,
    /// rd, rs1 and an AES round number as the immediate.
    round_number,
    /// rd and the index of a floating-point constant as the immediate.
    constant,
};

// Every instruction mym implements (BEH-ISA-002, BEH-ISA-003):
//
//     X(name, format, mask, match)
//
// A word is the instruction if (word & mask) == match, with two further
// rules that masks cannot express, which decode.cpp applies: an instruction
// with a rounding mode is not one if the mode is 5 or 6, which are reserved,
// and aes64ks1i takes round numbers 0 to 10 only. No word is two
// instructions, so the order means nothing.

// clang-format off
#define MYM_INTEGER_OPS(X)                                       \
    X(lui,        u,             0x0000007f, 0x00000037)         \
    X(auipc,      u,             0x0000007f, 0x00000017)         \
    X(jal,        j,             0x0000007f, 0x0000006f)         \
    X(jalr,       i,             0x0000707f, 0x00000067)         \
    X(beq,        b,             0x0000707f, 0x00000063)         \
    X(bne,        b,             0x0000707f, 0x00001063)         \
    X(blt,        b,             0x0000707f, 0x00004063)         \
    X(bge,        b,             0x0000707f, 0x00005063)         \
    X(bltu,       b,             0x0000707f, 0x00006063)         \
    X(bgeu,       b,             0x0000707f, 0x00007063)         \
    X(lb,         i,             0x0000707f, 0x00000003)         \
    X(lh,         i,             0x0000707f, 0x00001003)         \
    X(lw,         i,             0x0000707f, 0x00002003)         \
    X(ld,         i,             0x0000707f, 0x00003003)         \
    X(lbu,        i,             0x0000707f, 0x00004003)         \
    X(lhu,        i,             0x0000707f, 0x00005003)         \
    X(lwu,        i,             0x0000707f, 0x00006003)         \
    X(sb,         s,             0x0000707f, 0x00000023)         \
    X(sh,         s,             0x0000707f, 0x00001023)         \
    X(sw,         s,             0x0000707f, 0x00002023)         \
    X(sd,         s,             0x0000707f, 0x00003023)         \
    X(addi,       i,             0x0000707f, 0x00000013)         \
    X(slti,       i,             0x0000707f, 0x00002013)         \
    X(sltiu,      i,             0x0000707f, 0x00003013)         \
    X(xori,       i,             0x0000707f, 0x00004013)         \
    X(ori,        i,             0x0000707f, 0x00006013)         \
    X(andi,       i,             0x0000707f, 0x00007013)         \
    X(slli,       shift,         0xfc00707f, 0x00001013)         \
    X(srli,       shift,         0xfc00707f, 0x00005013)         \
    X(srai,       shift,         0xfc00707f, 0x40005013)         \
    X(addiw,      i,             0x0000707f, 0x0000001b)         \
    X(slliw,      shift_word,    0xfe00707f, 0x0000101b)         \
    X(srliw,      shift_word,    0xfe00707f, 0x0000501b)         \
    X(sraiw,      shift_word,    0xfe00707f, 0x4000501b)         \
    X(add,        r,             0xfe00707f, 0x00000033)         \
    X(sub,        r,             0xfe00707f, 0x40000033)         \
    X(sll,        r,             0xfe00707f, 0x00001033)         \
    X(slt,        r,             0xfe00707f, 0x00002033)         \
    X(sltu,       r,             0xfe00707f, 0x00003033)         \
    X(xor_,       r,             0xfe00707f, 0x00004033)         \
    X(srl,        r,             0xfe00707f, 0x00005033)         \
    X(sra,        r,             0xfe00707f, 0x40005033)         \
    X(or_,        r,             0xfe00707f, 0x00006033)         \
    X(and_,       r,             0xfe00707f, 0x00007033)         \
    X(addw,       r,             0xfe00707f, 0x0000003b)         \
    X(subw,       r,             0xfe00707f, 0x4000003b)         \
    X(sllw,       r,             0xfe00707f, 0x0000103b)         \
    X(srlw,       r,             0xfe00707f, 0x0000503b)         \
    X(sraw,       r,             0xfe00707f, 0x4000503b)         \
    /* fence, which pause is a case of, and fence.i (Zifencei) */ \
    X(fence,      none,          0x0000707f, 0x0000000f)         \
    X(fence_i,    none,          0x0000707f, 0x0000100f)         \
    X(ecall,      none,          0xffffffff, 0x00000073)         \
    X(ebreak,     none,          0xffffffff, 0x00100073)         \
    /* Privileged */                                             \
    X(mret,       none,          0xffffffff, 0x30200073)         \
    X(sret,       none,          0xffffffff, 0x10200073)         \
    X(wfi,        none,          0xffffffff, 0x10500073)         \
    X(sfence_vma, r,             0xfe007fff, 0x12000073)         \
    /* Zicsr */                                                  \
    X(csrrw,      csr,           0x0000707f, 0x00001073)         \
    X(csrrs,      csr,           0x0000707f, 0x00002073)         \
    X(csrrc,      csr,           0x0000707f, 0x00003073)         \
    X(csrrwi,     csr_immediate, 0x0000707f, 0x00005073)         \
    X(csrrsi,     csr_immediate, 0x0000707f, 0x00006073)         \
    X(csrrci,     csr_immediate, 0x0000707f, 0x00007073)         \
    /* M */                                                      \
    X(mul,        r,             0xfe00707f, 0x02000033)         \
    X(mulh,       r,             0xfe00707f, 0x02001033)         \
    X(mulhsu,     r,             0xfe00707f, 0x02002033)         \
    X(mulhu,      r,             0xfe00707f, 0x02003033)         \
    X(div,        r,             0xfe00707f, 0x02004033)         \
    X(divu,       r,             0xfe00707f, 0x02005033)         \
    X(rem,        r,             0xfe00707f, 0x02006033)         \
    X(remu,       r,             0xfe00707f, 0x02007033)         \
    X(mulw,       r,             0xfe00707f, 0x0200003b)         \
    X(divw,       r,             0xfe00707f, 0x0200403b)         \
    X(divuw,      r,             0xfe00707f, 0x0200503b)         \
    X(remw,       r,             0xfe00707f, 0x0200603b)         \
    X(remuw,      r,             0xfe00707f, 0x0200703b)         \
    /* A. The two ordering bits are not part of an encoding. */  \
    X(lr_w,       unary,         0xf9f0707f, 0x1000202f)         \
    X(sc_w,       r,             0xf800707f, 0x1800202f)         \
    X(amoswap_w,  r,             0xf800707f, 0x0800202f)         \
    X(amoadd_w,   r,             0xf800707f, 0x0000202f)         \
    X(amoxor_w,   r,             0xf800707f, 0x2000202f)         \
    X(amoand_w,   r,             0xf800707f, 0x6000202f)         \
    X(amoor_w,    r,             0xf800707f, 0x4000202f)         \
    X(amomin_w,   r,             0xf800707f, 0x8000202f)         \
    X(amomax_w,   r,             0xf800707f, 0xa000202f)         \
    X(amominu_w,  r,             0xf800707f, 0xc000202f)         \
    X(amomaxu_w,  r,             0xf800707f, 0xe000202f)         \
    X(lr_d,       unary,         0xf9f0707f, 0x1000302f)         \
    X(sc_d,       r,             0xf800707f, 0x1800302f)         \
    X(amoswap_d,  r,             0xf800707f, 0x0800302f)         \
    X(amoadd_d,   r,             0xf800707f, 0x0000302f)         \
    X(amoxor_d,   r,             0xf800707f, 0x2000302f)         \
    X(amoand_d,   r,             0xf800707f, 0x6000302f)         \
    X(amoor_d,    r,             0xf800707f, 0x4000302f)         \
    X(amomin_d,   r,             0xf800707f, 0x8000302f)         \
    X(amomax_d,   r,             0xf800707f, 0xa000302f)         \
    X(amominu_d,  r,             0xf800707f, 0xc000302f)         \
    X(amomaxu_d,  r,             0xf800707f, 0xe000302f)         \
    /* Zawrs */                                                  \
    X(wrs_nto,    none,          0xffffffff, 0x00d00073)         \
    X(wrs_sto,    none,          0xffffffff, 0x01d00073)         \
    /* Zimop: mop.r.n and mop.rr.n, for every n */               \
    X(mop_r,      unary,         0xb3c0707f, 0x81c04073)         \
    X(mop_rr,     r,             0xb200707f, 0x82004073)         \
    /* Zicbom, Zicboz */                                         \
    X(cbo_inval,  unary,         0xfff07fff, 0x0000200f)         \
    X(cbo_clean,  unary,         0xfff07fff, 0x0010200f)         \
    X(cbo_flush,  unary,         0xfff07fff, 0x0020200f)         \
    X(cbo_zero,   unary,         0xfff07fff, 0x0040200f)         \
    /* Zicond */                                                 \
    X(czero_eqz,  r,             0xfe00707f, 0x0e005033)         \
    X(czero_nez,  r,             0xfe00707f, 0x0e007033)         \
    /* Zba */                                                    \
    X(sh1add,     r,             0xfe00707f, 0x20002033)         \
    X(sh2add,     r,             0xfe00707f, 0x20004033)         \
    X(sh3add,     r,             0xfe00707f, 0x20006033)         \
    X(add_uw,     r,             0xfe00707f, 0x0800003b)         \
    X(sh1add_uw,  r,             0xfe00707f, 0x2000203b)         \
    X(sh2add_uw,  r,             0xfe00707f, 0x2000403b)         \
    X(sh3add_uw,  r,             0xfe00707f, 0x2000603b)         \
    X(slli_uw,    shift,         0xfc00707f, 0x0800101b)         \
    /* Zbb */                                                    \
    X(andn,       r,             0xfe00707f, 0x40007033)         \
    X(orn,        r,             0xfe00707f, 0x40006033)         \
    X(xnor,       r,             0xfe00707f, 0x40004033)         \
    X(clz,        unary,         0xfff0707f, 0x60001013)         \
    X(ctz,        unary,         0xfff0707f, 0x60101013)         \
    X(cpop,       unary,         0xfff0707f, 0x60201013)         \
    X(clzw,       unary,         0xfff0707f, 0x6000101b)         \
    X(ctzw,       unary,         0xfff0707f, 0x6010101b)         \
    X(cpopw,      unary,         0xfff0707f, 0x6020101b)         \
    X(min,        r,             0xfe00707f, 0x0a004033)         \
    X(minu,       r,             0xfe00707f, 0x0a005033)         \
    X(max,        r,             0xfe00707f, 0x0a006033)         \
    X(maxu,       r,             0xfe00707f, 0x0a007033)         \
    X(sext_b,     unary,         0xfff0707f, 0x60401013)         \
    X(sext_h,     unary,         0xfff0707f, 0x60501013)         \
    X(rol,        r,             0xfe00707f, 0x60001033)         \
    X(ror,        r,             0xfe00707f, 0x60005033)         \
    X(rori,       shift,         0xfc00707f, 0x60005013)         \
    X(rolw,       r,             0xfe00707f, 0x6000103b)         \
    X(rorw,       r,             0xfe00707f, 0x6000503b)         \
    X(roriw,      shift_word,    0xfe00707f, 0x6000501b)         \
    X(orc_b,      unary,         0xfff0707f, 0x28705013)         \
    X(rev8,       unary,         0xfff0707f, 0x6b805013)         \
    /* Zbc, Zbkc */                                              \
    X(clmul,      r,             0xfe00707f, 0x0a001033)         \
    X(clmulr,     r,             0xfe00707f, 0x0a002033)         \
    X(clmulh,     r,             0xfe00707f, 0x0a003033)         \
    /* Zbs */                                                    \
    X(bclr,       r,             0xfe00707f, 0x48001033)         \
    X(bclri,      shift,         0xfc00707f, 0x48001013)         \
    X(bext,       r,             0xfe00707f, 0x48005033)         \
    X(bexti,      shift,         0xfc00707f, 0x48005013)         \
    X(binv,       r,             0xfe00707f, 0x68001033)         \
    X(binvi,      shift,         0xfc00707f, 0x68001013)         \
    X(bset,       r,             0xfe00707f, 0x28001033)         \
    X(bseti,      shift,         0xfc00707f, 0x28001013)         \
    /* Zbkb. zext.h (Zbb) is packw with rs2 = x0. */             \
    X(pack,       r,             0xfe00707f, 0x08004033)         \
    X(packh,      r,             0xfe00707f, 0x08007033)         \
    X(packw,      r,             0xfe00707f, 0x0800403b)         \
    X(brev8,      unary,         0xfff0707f, 0x68705013)         \
    /* Zbkx */                                                   \
    X(xperm4,     r,             0xfe00707f, 0x28002033)         \
    X(xperm8,     r,             0xfe00707f, 0x28004033)         \
    /* Zknd, Zkne */                                             \
    X(aes64es,    r,             0xfe00707f, 0x32000033)         \
    X(aes64esm,   r,             0xfe00707f, 0x36000033)         \
    X(aes64ds,    r,             0xfe00707f, 0x3a000033)         \
    X(aes64dsm,   r,             0xfe00707f, 0x3e000033)         \
    X(aes64ks2,   r,             0xfe00707f, 0x7e000033)         \
    X(aes64im,    unary,         0xfff0707f, 0x30001013)         \
    X(aes64ks1i,  round_number,  0xff00707f, 0x31001013)         \
    /* Zknh */                                                   \
    X(sha256sum0, unary,         0xfff0707f, 0x10001013)         \
    X(sha256sum1, unary,         0xfff0707f, 0x10101013)         \
    X(sha256sig0, unary,         0xfff0707f, 0x10201013)         \
    X(sha256sig1, unary,         0xfff0707f, 0x10301013)         \
    X(sha512sum0, unary,         0xfff0707f, 0x10401013)         \
    X(sha512sum1, unary,         0xfff0707f, 0x10501013)         \
    X(sha512sig0, unary,         0xfff0707f, 0x10601013)         \
    X(sha512sig1, unary,         0xfff0707f, 0x10701013)         \
    /* Loads and stores of F, D and Zfhmin */                    \
    X(flh,        i,             0x0000707f, 0x00001007)         \
    X(flw,        i,             0x0000707f, 0x00002007)         \
    X(fld,        i,             0x0000707f, 0x00003007)         \
    X(fsh,        s,             0x0000707f, 0x00001027)         \
    X(fsw,        s,             0x0000707f, 0x00002027)         \
    X(fsd,        s,             0x0000707f, 0x00003027)

// Floating-point computation: F, D, Zfa and Zfhmin.
#define MYM_FP_OPS(X)                                            \
    X(fmadd_s,     r4_rounded,    0x0600007f, 0x00000043)        \
    X(fmadd_d,     r4_rounded,    0x0600007f, 0x02000043)        \
    X(fmsub_s,     r4_rounded,    0x0600007f, 0x00000047)        \
    X(fmsub_d,     r4_rounded,    0x0600007f, 0x02000047)        \
    X(fnmsub_s,    r4_rounded,    0x0600007f, 0x0000004b)        \
    X(fnmsub_d,    r4_rounded,    0x0600007f, 0x0200004b)        \
    X(fnmadd_s,    r4_rounded,    0x0600007f, 0x0000004f)        \
    X(fnmadd_d,    r4_rounded,    0x0600007f, 0x0200004f)        \
    X(fadd_s,      r_rounded,     0xfe00007f, 0x00000053)        \
    X(fadd_d,      r_rounded,     0xfe00007f, 0x02000053)        \
    X(fsub_s,      r_rounded,     0xfe00007f, 0x08000053)        \
    X(fsub_d,      r_rounded,     0xfe00007f, 0x0a000053)        \
    X(fmul_s,      r_rounded,     0xfe00007f, 0x10000053)        \
    X(fmul_d,      r_rounded,     0xfe00007f, 0x12000053)        \
    X(fdiv_s,      r_rounded,     0xfe00007f, 0x18000053)        \
    X(fdiv_d,      r_rounded,     0xfe00007f, 0x1a000053)        \
    X(fsqrt_s,     unary_rounded, 0xfff0007f, 0x58000053)        \
    X(fsqrt_d,     unary_rounded, 0xfff0007f, 0x5a000053)        \
    X(fsgnj_s,     r,             0xfe00707f, 0x20000053)        \
    X(fsgnj_d,     r,             0xfe00707f, 0x22000053)        \
    X(fsgnjn_s,    r,             0xfe00707f, 0x20001053)        \
    X(fsgnjn_d,    r,             0xfe00707f, 0x22001053)        \
    X(fsgnjx_s,    r,             0xfe00707f, 0x20002053)        \
    X(fsgnjx_d,    r,             0xfe00707f, 0x22002053)        \
    X(fmin_s,      r,             0xfe00707f, 0x28000053)        \
    X(fmin_d,      r,             0xfe00707f, 0x2a000053)        \
    X(fmax_s,      r,             0xfe00707f, 0x28001053)        \
    X(fmax_d,      r,             0xfe00707f, 0x2a001053)        \
    X(fminm_s,     r,             0xfe00707f, 0x28002053)        \
    X(fminm_d,     r,             0xfe00707f, 0x2a002053)        \
    X(fmaxm_s,     r,             0xfe00707f, 0x28003053)        \
    X(fmaxm_d,     r,             0xfe00707f, 0x2a003053)        \
    X(fle_s,       r,             0xfe00707f, 0xa0000053)        \
    X(fle_d,       r,             0xfe00707f, 0xa2000053)        \
    X(flt_s,       r,             0xfe00707f, 0xa0001053)        \
    X(flt_d,       r,             0xfe00707f, 0xa2001053)        \
    X(feq_s,       r,             0xfe00707f, 0xa0002053)        \
    X(feq_d,       r,             0xfe00707f, 0xa2002053)        \
    X(fleq_s,      r,             0xfe00707f, 0xa0004053)        \
    X(fleq_d,      r,             0xfe00707f, 0xa2004053)        \
    X(fltq_s,      r,             0xfe00707f, 0xa0005053)        \
    X(fltq_d,      r,             0xfe00707f, 0xa2005053)        \
    X(fcvt_w_s,    unary_rounded, 0xfff0007f, 0xc0000053)        \
    X(fcvt_w_d,    unary_rounded, 0xfff0007f, 0xc2000053)        \
    X(fcvt_wu_s,   unary_rounded, 0xfff0007f, 0xc0100053)        \
    X(fcvt_wu_d,   unary_rounded, 0xfff0007f, 0xc2100053)        \
    X(fcvt_l_s,    unary_rounded, 0xfff0007f, 0xc0200053)        \
    X(fcvt_l_d,    unary_rounded, 0xfff0007f, 0xc2200053)        \
    X(fcvt_lu_s,   unary_rounded, 0xfff0007f, 0xc0300053)        \
    X(fcvt_lu_d,   unary_rounded, 0xfff0007f, 0xc2300053)        \
    X(fcvt_s_w,    unary_rounded, 0xfff0007f, 0xd0000053)        \
    X(fcvt_d_w,    unary_rounded, 0xfff0007f, 0xd2000053)        \
    X(fcvt_s_wu,   unary_rounded, 0xfff0007f, 0xd0100053)        \
    X(fcvt_d_wu,   unary_rounded, 0xfff0007f, 0xd2100053)        \
    X(fcvt_s_l,    unary_rounded, 0xfff0007f, 0xd0200053)        \
    X(fcvt_d_l,    unary_rounded, 0xfff0007f, 0xd2200053)        \
    X(fcvt_s_lu,   unary_rounded, 0xfff0007f, 0xd0300053)        \
    X(fcvt_d_lu,   unary_rounded, 0xfff0007f, 0xd2300053)        \
    X(fmv_x_w,     unary,         0xfff0707f, 0xe0000053)        \
    X(fmv_x_d,     unary,         0xfff0707f, 0xe2000053)        \
    X(fclass_s,    unary,         0xfff0707f, 0xe0001053)        \
    X(fclass_d,    unary,         0xfff0707f, 0xe2001053)        \
    X(fmv_w_x,     unary,         0xfff0707f, 0xf0000053)        \
    X(fmv_d_x,     unary,         0xfff0707f, 0xf2000053)        \
    X(fcvt_s_d,    unary_rounded, 0xfff0007f, 0x40100053)        \
    X(fcvt_d_s,    unary_rounded, 0xfff0007f, 0x42000053)        \
    /* Zfa */                                                    \
    X(fli_s,       constant,      0xfff0707f, 0xf0100053)        \
    X(fli_d,       constant,      0xfff0707f, 0xf2100053)        \
    X(fround_s,    unary_rounded, 0xfff0007f, 0x40400053)        \
    X(fround_d,    unary_rounded, 0xfff0007f, 0x42400053)        \
    X(froundnx_s,  unary_rounded, 0xfff0007f, 0x40500053)        \
    X(froundnx_d,  unary_rounded, 0xfff0007f, 0x42500053)        \
    X(fcvtmod_w_d, unary,         0xfff0707f, 0xc2801053)        \
    /* Zfhmin */                                                 \
    X(fcvt_s_h,    unary_rounded, 0xfff0007f, 0x40200053)        \
    X(fcvt_d_h,    unary_rounded, 0xfff0007f, 0x42200053)        \
    X(fcvt_h_s,    unary_rounded, 0xfff0007f, 0x44000053)        \
    X(fcvt_h_d,    unary_rounded, 0xfff0007f, 0x44100053)        \
    X(fmv_x_h,     unary,         0xfff0707f, 0xe4000053)        \
    X(fmv_h_x,     unary,         0xfff0707f, 0xf4000053)

#define MYM_OPS(X) MYM_INTEGER_OPS(X) MYM_FP_OPS(X)
// clang-format on

/// An instruction. `illegal` is every word that is not one of the others.
enum class Op : u16 {
    illegal,
#define MYM_OP_ENUMERATOR(name, format, mask, match) name,
    MYM_OPS(MYM_OP_ENUMERATOR)
#undef MYM_OP_ENUMERATOR
        count,
};

inline constexpr std::size_t op_count = static_cast<std::size_t>(Op::count);

/// What the table above says of one instruction.
struct OpInfo {
    std::string_view name;
    Format format;
    u32 mask;
    u32 match;
};

/// Indexed by Op. `illegal` matches nothing.
inline constexpr std::array<OpInfo, op_count> op_info = {
    {{"illegal", Format::none, 0, 0xffff'ffffu},
#define MYM_OP_INFO(name, format, mask, match) {#name, Format::format, mask, match},
     MYM_OPS(MYM_OP_INFO)
#undef MYM_OP_INFO
    }};

constexpr const OpInfo& info(Op op) noexcept {
    return op_info[static_cast<std::size_t>(op)];
}

// --- Fields -------------------------------------------------------------------

constexpr u32 rd_of(u32 instruction) noexcept {
    return (instruction >> 7) & 31;
}
constexpr u32 rs1_of(u32 instruction) noexcept {
    return (instruction >> 15) & 31;
}
constexpr u32 rs2_of(u32 instruction) noexcept {
    return (instruction >> 20) & 31;
}
constexpr u32 rs3_of(u32 instruction) noexcept {
    return instruction >> 27;
}
/// funct3, which for an instruction with a rounding mode is the mode.
constexpr u32 funct3_of(u32 instruction) noexcept {
    return (instruction >> 12) & 7;
}
/// The CSR address of a Zicsr instruction.
constexpr u32 csr_of(u32 instruction) noexcept {
    return instruction >> 20;
}
constexpr u32 shamt_of(u32 instruction) noexcept {
    return (instruction >> 20) & 63;
}

constexpr u64 imm_i(u32 instruction) noexcept {
    return sext(instruction >> 20, 12);
}
constexpr u64 imm_s(u32 instruction) noexcept {
    return sext(((instruction >> 25) << 5) | ((instruction >> 7) & 0x1f), 12);
}
constexpr u64 imm_b(u32 instruction) noexcept {
    return sext(((instruction >> 31) << 12) | (((instruction >> 7) & 1) << 11) |
                    (((instruction >> 25) & 0x3f) << 5) | (((instruction >> 8) & 0xf) << 1),
                13);
}
constexpr u64 imm_u(u32 instruction) noexcept {
    return sext32(instruction & 0xffff'f000u);
}
constexpr u64 imm_j(u32 instruction) noexcept {
    return sext(((instruction >> 31) << 20) | (((instruction >> 12) & 0xff) << 12) |
                    (((instruction >> 20) & 1) << 11) | (((instruction >> 21) & 0x3ff) << 1),
                21);
}

// --- Classification -----------------------------------------------------------

/// The lookup tables of classify(), built once from op_info.
///
/// An entry is an Op, alone or with flags that say the Op is not settled yet.
struct DecodeTables {
    /// In by_opcode: funct7 is needed too. In by_funct7: the rest of the
    /// entry is not an Op but the number of the group of by_rs2 to look in.
    static constexpr u16 more = 0x8000;
    /// The Op is only a candidate: the encoding fixes bits that no table
    /// looked at, which its mask and match must settle.
    static constexpr u16 check = 0x4000;
    static constexpr u16 flags = more | check;
    static constexpr u32 without_flags = 0x3fff;
    static constexpr std::size_t by_rs2_groups = 40;

    /// Indexed by the major opcode and funct3.
    std::array<u16, 1 << 10> by_opcode;
    /// Indexed by the major opcode without its low two bits, funct3 and
    /// funct7. Only what by_opcode sends here is filled in.
    std::array<u16, 1 << 15> by_funct7;
    /// Groups of 32, indexed by the rs2 field.
    std::array<u16, by_rs2_groups * 32> by_rs2;
};

/// The tables. Built on first use; an interpreter loop fetches them once.
const DecodeTables& decode_tables() noexcept;

/// Which instruction a 32-bit word is. The one place that decides it.
///
/// One lookup settles most of the instructions that programs execute, and a
/// second, whose index does not wait for the first, nearly all of the rest:
/// so the instruction is known as soon as its bits are. The few encodings
/// that fix the rs2 field or a register go on to narrow down by rs2 and to
/// compare with their mask and match.
inline Op classify(const DecodeTables& tables, u32 instruction) noexcept {
    u32 entry = tables.by_opcode[(instruction & 0x7f) | ((instruction >> 5) & 0x380)];
    if ((entry & DecodeTables::flags) != 0) {
        entry = tables.by_funct7[((instruction >> 2) & 0x1f) | ((instruction >> 7) & 0xe0) |
                                 ((instruction >> 17) & 0x7f00)];
        if ((entry & DecodeTables::flags) != 0) [[unlikely]] {
            if ((entry & DecodeTables::more) != 0) {
                entry =
                    tables
                        .by_rs2[((entry & DecodeTables::without_flags) << 5) | rs2_of(instruction)];
            }
            if ((entry & DecodeTables::check) != 0) {
                entry &= DecodeTables::without_flags;
                const OpInfo& candidate = op_info[entry];
                if ((instruction & candidate.mask) != candidate.match) {
                    return Op::illegal;
                }
            }
        }
    }
    // The tables hold nothing but instructions.
    return static_cast<Op>(entry); // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange)
}

inline Op classify(u32 instruction) noexcept {
    return classify(decode_tables(), instruction);
}

/// The same answer as classify(), found by trying each instruction in turn.
/// Slow and plainly right: it is what the tables are built from and tested
/// against.
Op classify_reference(u32 instruction) noexcept;

// --- Decoding -----------------------------------------------------------------

/// A decoded instruction: what it is and its operands, as its Format lays
/// them out. Fields the format does not use are zero.
struct Decoded {
    Op op = Op::illegal;
    u8 rd = 0;
    u8 rs1 = 0;
    u8 rs2 = 0;
    u8 rs3 = 0;
    /// The rounding mode field.
    u8 rm = 0;
    /// The immediate, sign-extended where the instruction sign-extends it.
    i64 imm = 0;

    friend bool operator==(const Decoded&, const Decoded&) = default;
};

/// Decodes a 32-bit instruction.
Decoded decode(u32 instruction) noexcept;

} // namespace mym
