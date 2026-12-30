// The extensions beyond RV64GC and the bit-manipulation set: scalar
// cryptography, Zicond, the cache-block instructions, the may-be-operations,
// Zfa and Zfhmin (BEH-ISA-002).

#include "core/crypto.hpp"
#include "core/fp.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstring>

using namespace rv;
using mym::u16;
using mym::u32;
using mym::u64;
using mym::u8;
using mymtest::ram_base;
using mymtest::TestMachine;

namespace {

namespace crypto = mym::crypto;
namespace fp = mym::fp;
namespace csr = mym::csr;
namespace cause = mym::cause;

constexpr u64 handler = ram_base + 0x400;
constexpr u32 t3 = 28;

u64 bits(double value) {
    return std::bit_cast<u64>(value);
}

/// A machine with the floating-point unit on and a trap handler address set.
struct FpMachine : TestMachine {
    explicit FpMachine(std::initializer_list<u32> words) : TestMachine(words) {
        machine.write_csr(0, csr::mstatus, mym::mstatus::fs);
        hart.mtvec = handler;
    }
};

u64 load64(const u8* bytes) {
    return mym::load_le<u64>(bytes);
}

} // namespace

// --- Scalar cryptography ----------------------------------------------------------

// Zkne: the example of FIPS 197, appendix C.1, encrypted with the
// instructions as a guest would use them.
TEST(Crypto, AesInstructionsEncryptTheFips197Example) {
    u8 key[16];
    u8 text[16];
    for (unsigned index = 0; index < 16; ++index) {
        key[index] = static_cast<u8>(index);
        text[index] = static_cast<u8>(index * 0x11);
    }
    u64 round_low = load64(key);
    u64 round_high = load64(key + 8);
    u64 low = load64(text) ^ round_low;
    u64 high = load64(text + 8) ^ round_high;
    for (u32 round = 0; round < 10; ++round) {
        const u64 schedule = crypto::aes64ks1i(round_high, round);
        round_low = crypto::aes64ks2(schedule, round_low);
        round_high = crypto::aes64ks2(round_low, round_high);
        const bool last = round == 9;
        const u64 next_low = last ? crypto::aes64es(low, high) : crypto::aes64esm(low, high);
        const u64 next_high = last ? crypto::aes64es(high, low) : crypto::aes64esm(high, low);
        low = next_low ^ round_low;
        high = next_high ^ round_high;
    }
    EXPECT_EQ(low, 0x3004'7b6a'd8e0'c469u);
    EXPECT_EQ(high, 0x5ac5'b470'80b7'cdd8u);
}

// Zknd undoes Zkne.
TEST(Crypto, AesDecryptionInvertsEncryption) {
    const u64 low = 0x0123'4567'89ab'cdef;
    const u64 high = 0xfedc'ba98'7654'3210;
    const u64 sub_low = crypto::aes64es(low, high);
    const u64 sub_high = crypto::aes64es(high, low);
    EXPECT_EQ(crypto::aes64ds(sub_low, sub_high), low);
    EXPECT_EQ(crypto::aes64ds(sub_high, sub_low), high);
    EXPECT_EQ(crypto::aes64im(crypto::aes64esm(low, high)), sub_low);
    const u64 mixed_low = crypto::aes64esm(low, high);
    const u64 mixed_high = crypto::aes64esm(high, low);
    EXPECT_EQ(crypto::aes64dsm(crypto::aes64im(mixed_low), crypto::aes64im(mixed_high)),
              crypto::aes64im(low))
        << "the equivalent inverse cipher's round";
}

// Zknh: one block of SHA-256 over "abc" (FIPS 180-4, appendix B.1). IMP-INT-005:
// these functions are integer arithmetic, the same on every host.
TEST(Crypto, Sha256InstructionsHashAbc) {
    constexpr u32 constants[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    const auto low = [](u64 v) { return static_cast<u32>(v); };
    u32 w[64] = {0x61626380, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 24};
    for (unsigned t = 16; t < 64; ++t) {
        w[t] = low(crypto::sha256sig1(w[t - 2])) + w[t - 7] + low(crypto::sha256sig0(w[t - 15])) +
               w[t - 16];
    }
    u32 h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    u32 s[8];
    std::memcpy(s, h, sizeof(s));
    for (unsigned t = 0; t < 64; ++t) {
        const u32 choose = (s[4] & s[5]) ^ (~s[4] & s[6]);
        const u32 majority = (s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]);
        const u32 t1 = s[7] + low(crypto::sha256sum1(s[4])) + choose + constants[t] + w[t];
        const u32 t2 = low(crypto::sha256sum0(s[0])) + majority;
        for (unsigned index = 7; index > 0; --index) {
            s[index] = s[index - 1];
        }
        s[4] += t1;
        s[0] = t1 + t2;
    }
    EXPECT_EQ(h[0] + s[0], 0xba7816bfu);
    EXPECT_EQ(h[1] + s[1], 0x8f01cfeau);
    EXPECT_EQ(h[7] + s[7], 0xf20015adu);
    EXPECT_EQ(crypto::sha256sum0(0x8000'0000), 0x2004'0200u);
    EXPECT_EQ(crypto::sha256sum0(2), 0xffff'ffff'8010'0800u)
        << "results are sign-extended 32-bit values";
    EXPECT_EQ(crypto::sha256sig0(1), 0x0200'4000u);
}

TEST(Crypto, Sha512Functions) {
    // Each is three shifts or rotations of a single set bit.
    EXPECT_EQ(crypto::sha512sum0(1), (u64{1} << 36) | (u64{1} << 30) | (u64{1} << 25));
    EXPECT_EQ(crypto::sha512sum1(1), (u64{1} << 50) | (u64{1} << 46) | (u64{1} << 23));
    EXPECT_EQ(crypto::sha512sig0(u64{1} << 63), (u64{1} << 62) | (u64{1} << 55) | (u64{1} << 56));
    EXPECT_EQ(crypto::sha512sig1(u64{1} << 63), (u64{1} << 44) | (u64{1} << 2) | (u64{1} << 57));
}

TEST(Crypto, BitAndElementPermutations) {
    EXPECT_EQ(crypto::reverse_bits_in_bytes(0x0180'f00f'1234'5678), 0x8001'0ff0'482c'6a1eu);
    // xperm8: each byte of the index picks a byte of the table, or zero.
    EXPECT_EQ(crypto::permute(0x8877'6655'4433'2211, 0x0001'0207'08ff'0300, 8),
              0x1122'3388'0000'4411u);
    EXPECT_EQ(crypto::permute(0xfedc'ba98'7654'3210, 0x0123'4567'89ab'cdef, 4),
              0x0123'4567'89ab'cdefu);
}

// --- Decoding ---------------------------------------------------------------------

// The instruction words of each extension reach the right operation.
TEST(Extensions, DecodeIntegerInstructions) {
    constexpr u64 x = 0x0123'4567'89ab'cdef;
    constexpr u64 y = 0x0f0e'0d0c'0b0a'0908;
    struct Case {
        const char* name;
        u32 word;
        u64 expected;
    };
    const Case cases[] = {
        {"pack", op(0x04, 4, a2, a0, a1), (y << 32) | (x & 0xffff'ffff)},
        {"packh", op(0x04, 7, a2, a0, a1), 0x08ef},
        {"packw", op32(0x04, 4, a2, a0, a1), mym::sext32(0x0908'cdef)},
        {"zext.h", op32(0x04, 4, a2, a0, zero), 0xcdef},
        {"brev8", op_imm(0x687, 5, a2, a0), crypto::reverse_bits_in_bytes(x)},
        {"xperm4", op(0x14, 2, a2, a0, a1), crypto::permute(x, y, 4)},
        {"xperm8", op(0x14, 4, a2, a0, a1), crypto::permute(x, y, 8)},
        {"czero.eqz, condition non-zero", op(0x07, 5, a2, a0, a1), x},
        {"czero.eqz, condition zero", op(0x07, 5, a2, a0, zero), 0},
        {"czero.nez, condition non-zero", op(0x07, 7, a2, a0, a1), 0},
        {"czero.nez, condition zero", op(0x07, 7, a2, a0, zero), x},
        {"sha256sum0", op_imm(0x100, 1, a2, a0), crypto::sha256sum0(x)},
        {"sha256sum1", op_imm(0x101, 1, a2, a0), crypto::sha256sum1(x)},
        {"sha256sig0", op_imm(0x102, 1, a2, a0), crypto::sha256sig0(x)},
        {"sha256sig1", op_imm(0x103, 1, a2, a0), crypto::sha256sig1(x)},
        {"sha512sum0", op_imm(0x104, 1, a2, a0), crypto::sha512sum0(x)},
        {"sha512sum1", op_imm(0x105, 1, a2, a0), crypto::sha512sum1(x)},
        {"sha512sig0", op_imm(0x106, 1, a2, a0), crypto::sha512sig0(x)},
        {"sha512sig1", op_imm(0x107, 1, a2, a0), crypto::sha512sig1(x)},
        {"aes64es", op(0x19, 0, a2, a0, a1), crypto::aes64es(x, y)},
        {"aes64esm", op(0x1b, 0, a2, a0, a1), crypto::aes64esm(x, y)},
        {"aes64ds", op(0x1d, 0, a2, a0, a1), crypto::aes64ds(x, y)},
        {"aes64dsm", op(0x1f, 0, a2, a0, a1), crypto::aes64dsm(x, y)},
        {"aes64ks2", op(0x3f, 0, a2, a0, a1), crypto::aes64ks2(x, y)},
        {"aes64im", op_imm(0x300, 1, a2, a0), crypto::aes64im(x)},
        {"aes64ks1i 3", op_imm(0x313, 1, a2, a0), crypto::aes64ks1i(x, 3)},
        {"aes64ks1i 10", op_imm(0x31a, 1, a2, a0), crypto::aes64ks1i(x, 10)},
        // Zimop: may-be-operations write zero.
        {"mop.r.0", 0x81c0'4073u | (a2 << 7) | (a0 << 15), 0},
        {"mop.r.31", 0xcdf0'4073u | (a2 << 7) | (a0 << 15), 0},
        {"mop.rr.0", 0x8200'4073u | (a2 << 7) | (a0 << 15) | (a1 << 20), 0},
        {"mop.rr.7", 0xce00'4073u | (a2 << 7) | (a0 << 15) | (a1 << 20), 0},
    };
    for (const Case& c : cases) {
        TestMachine m({c.word});
        m.hart.mtvec = handler;
        m.hart.x[a0] = x;
        m.hart.x[a1] = y;
        m.hart.x[a2] = 0x5555;
        m.step();
        EXPECT_EQ(m.hart.mcause, 0u) << c.name;
        EXPECT_EQ(m.hart.x[a2], c.expected) << c.name;
    }
}

// BEH-ISA-004: what lies beside the new encodings stays illegal.
TEST(Extensions, ReservedNeighboursAreIllegal) {
    const u32 illegal[] = {
        op_imm(0x31b, 1, a2, a0), // aes64ks1i with round 11
        op_imm(0x108, 1, a2, a0), // beyond the SHA-512 functions
        op_imm(0x688, 5, a2, a0), // beside brev8
        0x8000'4073,              // SYSTEM funct3 4 that is not a may-be-operation
        cbo(3, a0),               // between cbo.flush and cbo.zero
        cbo(4, a0) | (1u << 7),   // cbo.zero with a destination register
        op_fp(0x22, 0, 0, 0, 2),  // fcvt.h.h
        op_fp(0x02, 0, 0, 0, 0),  // fadd.h: Zfhmin has no arithmetic
        op_fp(0x72, 1, a0, 0, 0), // fclass.h: likewise
        op_fp(0x7a, 0, 0, 0, 1),  // fli.h needs Zfh
        op_fp(0x61, 0, a0, 0, 8), // fcvtmod.w.d must name round-toward-zero
        op_fp(0x60, 1, a0, 0, 8), // there is no fcvtmod.w.s
        op_fp(0x51, 3, a0, 0, 0), // between flt and fleq
        op_fp(0x21, 5, 0, 0, 4),  // fround.d with a reserved rounding mode
    };
    for (const u32 word : illegal) {
        FpMachine m({word});
        m.step();
        EXPECT_EQ(m.hart.mcause, cause::illegal_instruction) << std::hex << word;
    }
}

// Zcmop and the hints: defined to do nothing, and must not trap.
TEST(Extensions, HintsAndCompressedMopsDoNothing) {
    TestMachine m({
        0x0001'6081,              // c.mop.1, c.nop
        0x0100'000f,              // pause (Zihintpause)
        0x0020'6013,              // prefetch.r 0(zero) (Zicbop)
        op(0, 0, zero, zero, t0), // ntl.all (Zihintntl)
        0x00d0'0073,              // wrs.nto (Zawrs)
        0x01d0'0073,              // wrs.sto
    });
    m.hart.mtvec = handler;
    const std::array<u64, 32> before = std::to_array(m.hart.x);
    m.step(7);
    EXPECT_EQ(m.hart.mcause, 0u);
    EXPECT_EQ(m.hart.pc, ram_base + 24);
    EXPECT_EQ(std::to_array(m.hart.x), before);
}

// BEH-ARCH-012: Zicboz and Zicbom, and their enables in menvcfg and senvcfg.
TEST(Extensions, CacheBlockOperations) {
    TestMachine m({cbo(4, a0), cbo(0, a0), cbo(1, a0), cbo(2, a0), cbo(4, a1), cbo(1, a1)});
    m.hart.mtvec = handler;
    for (u64 offset = 0; offset < 0x100; offset += 8) {
        m.write64(ram_base + 0x2000 + offset, ~u64{0});
    }
    m.hart.x[a0] = ram_base + 0x2000 + 0x47; // inside the second 64-byte block
    m.hart.x[a1] = 0x1000;                   // nothing there
    m.step(4);
    EXPECT_EQ(m.hart.mcause, 0u);
    EXPECT_EQ(m.read64(ram_base + 0x2038), ~u64{0});
    for (u64 offset = 0x40; offset < 0x80; offset += 8) {
        EXPECT_EQ(m.read64(ram_base + 0x2000 + offset), 0u);
    }
    EXPECT_EQ(m.read64(ram_base + 0x2080), ~u64{0});
    m.step();
    EXPECT_EQ(m.hart.mcause, cause::store_access);
    m.hart.pc = ram_base + 20;
    m.hart.mcause = 0;
    m.step();
    EXPECT_EQ(m.hart.mcause, cause::store_access) << "management faults are store faults";
    EXPECT_EQ(m.hart.mtval, 0x1000u);

    const auto illegal_in = [](u32 mode, u32 word, u64 menvcfg, u64 senvcfg) {
        TestMachine n({word});
        n.hart.mtvec = handler;
        n.hart.pmpaddr[0] = ~u64{0} >> 10;
        n.hart.pmpcfg[0] = 0x1f;
        n.hart.x[a0] = ram_base + 0x2000;
        n.machine.write_csr(0, csr::menvcfg, menvcfg);
        n.machine.write_csr(0, csr::senvcfg, senvcfg);
        n.enter(mode);
        n.step();
        return n.hart.mcause == cause::illegal_instruction;
    };
    namespace envcfg = mym::envcfg;
    namespace mode = mym::privilege;
    EXPECT_TRUE(illegal_in(mode::supervisor, cbo(4, a0), 0, 0));
    EXPECT_FALSE(illegal_in(mode::supervisor, cbo(4, a0), envcfg::cbze, 0));
    EXPECT_TRUE(illegal_in(mode::user, cbo(4, a0), envcfg::cbze, 0));
    EXPECT_FALSE(illegal_in(mode::user, cbo(4, a0), envcfg::cbze, envcfg::cbze));
    EXPECT_TRUE(illegal_in(mode::supervisor, cbo(1, a0), envcfg::cbze, 0));
    EXPECT_FALSE(illegal_in(mode::supervisor, cbo(2, a0), envcfg::cbcfe, 0));
    EXPECT_TRUE(illegal_in(mode::supervisor, cbo(0, a0), envcfg::cbcfe, 0));
    EXPECT_FALSE(illegal_in(mode::supervisor, cbo(0, a0), u64{1} << 4, 0));
}

// --- Zfa --------------------------------------------------------------------------

TEST(Zfa, LoadsImmediates) {
    FpMachine m({
        op_fp(0x79, 0, 1, 16, 1), // fli.d f1, 1.0
        op_fp(0x79, 0, 2, 0, 1),  // -1.0
        op_fp(0x79, 0, 3, 1, 1),  // the smallest normal
        op_fp(0x79, 0, 4, 30, 1), // infinity
        op_fp(0x79, 0, 5, 31, 1), // NaN
        op_fp(0x78, 0, 6, 9, 1),  // fli.s f6, 0.3125
        op_fp(0x78, 0, 7, 1, 1),
        op_fp(0x78, 0, 8, 29, 1), // 65536.0
    });
    m.step(8);
    EXPECT_EQ(m.hart.mcause, 0u);
    EXPECT_EQ(m.hart.f[1], bits(1.0));
    EXPECT_EQ(m.hart.f[2], bits(-1.0));
    EXPECT_EQ(m.hart.f[3], 0x0010'0000'0000'0000u);
    EXPECT_EQ(m.hart.f[4], 0x7ff0'0000'0000'0000u);
    EXPECT_EQ(m.hart.f[5], fp::canonical_nan64);
    EXPECT_EQ(m.hart.f[6], fp::box(std::bit_cast<u32>(0.3125F)));
    EXPECT_EQ(m.hart.f[7], fp::box(0x0080'0000u));
    EXPECT_EQ(m.hart.f[8], fp::box(std::bit_cast<u32>(65536.0F)));
    for (u32 index = 2; index < 30; ++index) {
        EXPECT_GT(fp::value(fp::load_immediate(index + 1)), fp::value(fp::load_immediate(index)))
            << "the table is in increasing order: " << index;
    }
}

TEST(Zfa, MinimumMaximumAndComparisonsWithNans) {
    FpMachine m({
        op_fp(0x15, 2, 3, 1, 2),  // fminm.d f3, f1, f2
        op_fp(0x15, 3, 4, 1, 2),  // fmaxm.d
        op_fp(0x15, 2, 5, 1, 6),  // fminm.d with a NaN
        op_fp(0x15, 1, 7, 1, 6),  // fmax.d with a NaN, for contrast
        op_fp(0x51, 4, a0, 1, 2), // fleq.d
        op_fp(0x51, 5, a1, 2, 1), // fltq.d
        op_fp(0x51, 4, a2, 1, 6), // fleq.d with a NaN
    });
    m.hart.f[1] = bits(-0.0);
    m.hart.f[2] = bits(0.0);
    m.hart.f[6] = fp::canonical_nan64;
    m.hart.x[a2] = 9;
    m.step(7);
    EXPECT_EQ(m.hart.f[3], bits(-0.0));
    EXPECT_EQ(m.hart.f[4], bits(0.0));
    EXPECT_EQ(m.hart.f[5], fp::canonical_nan64);
    EXPECT_EQ(m.hart.f[7], bits(-0.0));
    EXPECT_EQ(m.hart.x[a0], 1u);
    EXPECT_EQ(m.hart.x[a1], 0u);
    EXPECT_EQ(m.hart.x[a2], 0u);
    EXPECT_EQ(m.machine.read_csr(0, csr::fflags), 0u) << "a quiet NaN is not invalid here";

    u32 flags = 0;
    EXPECT_FALSE(fp::compare_quiet<u64>(0x7ff0'0000'0000'0001, bits(1.0), 0, flags));
    EXPECT_EQ(flags, fp::flag::invalid) << "a signalling NaN is";
}

// fround and froundnx against the C library, under every rounding mode
// (IMP-INT-005).
TEST(Zfa, RoundsToIntegers) {
    const double values[] = {0.0,
                             0.25,
                             0.5,
                             0.75,
                             1.0,
                             1.5,
                             2.5,
                             3.5,
                             1e-300,
                             0.49999,
                             0.50001,
                             123.456,
                             4503599627370495.5,
                             1e15,
                             1e16,
                             1e300,
                             2251799813685247.5,
                             8388607.5,
                             0.9999,
                             1.0001,
                             7.0,
                             1073741824.5};
    for (const double magnitude : values) {
        for (const double value : {magnitude, -magnitude}) {
            const struct {
                unsigned rm;
                double expected;
            } modes[] = {
                {fp::rounding::nearest_even, std::nearbyint(value)},
                {fp::rounding::toward_zero, std::trunc(value)},
                {fp::rounding::down, std::floor(value)},
                {fp::rounding::up, std::ceil(value)},
                {fp::rounding::nearest_max_magnitude, std::round(value)},
            };
            for (const auto& mode : modes) {
                u32 flags = 0;
                EXPECT_EQ(fp::round_to_integer<u64>(bits(value), mode.rm, true, flags),
                          bits(mode.expected))
                    << value << " under mode " << mode.rm;
                EXPECT_EQ(flags, mode.expected == value ? 0u : fp::flag::inexact) << value;
                flags = 0;
                fp::round_to_integer<u64>(bits(value), mode.rm, false, flags);
                EXPECT_EQ(flags, 0u) << "fround does not report inexact";

                const auto single = static_cast<float>(value);
                const float expected_single =
                    mode.rm == fp::rounding::nearest_even  ? std::nearbyint(single)
                    : mode.rm == fp::rounding::toward_zero ? std::trunc(single)
                    : mode.rm == fp::rounding::down        ? std::floor(single)
                    : mode.rm == fp::rounding::up          ? std::ceil(single)
                                                           : std::round(single);
                EXPECT_EQ(
                    fp::round_to_integer<u32>(std::bit_cast<u32>(single), mode.rm, false, flags),
                    std::bit_cast<u32>(expected_single))
                    << single << " under mode " << mode.rm;
            }
        }
    }
    u32 flags = 0;
    EXPECT_EQ(fp::round_to_integer<u64>(0x7ff0'0000'0000'0001, 0, true, flags),
              fp::canonical_nan64);
    EXPECT_EQ(flags, fp::flag::invalid);
    EXPECT_EQ(fp::round_to_integer<u64>(0x7ff0'0000'0000'0000, 0, true, flags),
              0x7ff0'0000'0000'0000u);

    FpMachine m({op_fp(0x21, 0, 2, 1, 4), op_fp(0x20, 1, 4, 3, 5)}); // fround.d, froundnx.s rtz
    m.hart.f[1] = bits(2.5);
    m.hart.f[3] = fp::box(std::bit_cast<u32>(-7.9F));
    m.step(2);
    EXPECT_EQ(m.hart.f[2], bits(2.0));
    EXPECT_EQ(m.hart.f[4], fp::box(std::bit_cast<u32>(-7.0F)));
}

// fcvtmod.w.d is the conversion JavaScript defines: truncate, then reduce
// modulo 2^32.
TEST(Zfa, ConvertsModulo) {
    struct Case {
        double value;
        u64 expected;
        u32 flags;
    };
    const u32 nv = fp::flag::invalid;
    const u32 nx = fp::flag::inexact;
    const Case cases[] = {
        {0.0, 0, 0},
        {-0.0, 0, 0},
        {1.0, 1, 0},
        {-1.0, ~u64{0}, 0},
        {1.5, 1, nx},
        {-1.5, ~u64{0}, nx},
        {0.25, 0, nx},
        {5e-324, 0, nx},
        {2147483647.0, 0x7fff'ffff, 0},
        {2147483648.0, 0xffff'ffff'8000'0000, nv},
        {-2147483648.0, 0xffff'ffff'8000'0000, 0},
        {-2147483648.5, 0xffff'ffff'8000'0000, nx},
        {-2147483649.0, 0x7fff'ffff, nv},
        {4294967296.0, 0, nv},
        {4294967297.0, 1, nv},
        {0x1p52 + 3, 3, nv},
        {0x1p63, 0, nv},
        {0x1p84 * 3, 0, nv},
        {0x1p62 + 0x1p31, 0xffff'ffff'8000'0000, nv},
        {std::numeric_limits<double>::infinity(), 0, nv},
        {std::numeric_limits<double>::quiet_NaN(), 0, nv},
    };
    for (const Case& c : cases) {
        u32 flags = 0;
        EXPECT_EQ(fp::to_integer_modular(bits(c.value), flags), c.expected) << c.value;
        EXPECT_EQ(flags, c.flags) << c.value;
    }
    FpMachine m({op_fp(0x61, 1, a0, 1, 8)});
    m.hart.f[1] = bits(-4294967295.0);
    m.step();
    EXPECT_EQ(m.hart.x[a0], 1u);
}

// --- Zfhmin -----------------------------------------------------------------------

// Every half-precision number widens exactly and narrows back to itself.
TEST(Zfhmin, WideningIsExactForEveryValue) {
    for (u32 half = 0; half < 0x10000; ++half) {
        const auto h = static_cast<u16>(half);
        u32 flags = 0;
        const u64 wide = fp::widen16(h, flags);
        const bool is_nan = (h & 0x7c00) == 0x7c00 && (h & 0x3ff) != 0;
        if (is_nan) {
            ASSERT_EQ(wide, fp::canonical_nan64);
            ASSERT_EQ(flags, (h & 0x200) == 0 ? fp::flag::invalid : 0u);
            continue;
        }
        ASSERT_EQ(flags, 0u);
        for (unsigned rm = 0; rm < 5; ++rm) {
            ASSERT_EQ(fp::narrow16(wide, rm, flags), h) << std::hex << half;
        }
        ASSERT_EQ(flags, 0u) << std::hex << half;
        // The value itself: a subnormal is fraction * 2^-24.
        if ((h & 0x7c00) == 0) {
            ASSERT_EQ(fp::value(wide),
                      std::ldexp((h & 0x8000) != 0 ? -1.0 : 1.0, -24) * (h & 0x3ff));
        }
    }
}

// BEH-FP-001: conversions round correctly. Narrowing is done in software, so
// every rounding mode and its flags are exact too.
TEST(Zfhmin, NarrowingRoundsAndFlags) {
    struct Case {
        double value;
        unsigned rm;
        u16 expected;
        u32 flags;
    };
    const u32 nx = fp::flag::inexact;
    const u32 uf = fp::flag::underflow | nx;
    const u32 of = fp::flag::overflow | nx;
    namespace r = fp::rounding;
    const Case cases[] = {
        {1.0, r::nearest_even, 0x3c00, 0},
        {-2.0, r::nearest_even, 0xc000, 0},
        {65504.0, r::nearest_even, 0x7bff, 0},
        {1.0 + 0x1p-11, r::nearest_even, 0x3c00, nx}, // a tie, to even
        {1.0 + 0x1p-11, r::nearest_max_magnitude, 0x3c01, nx},
        {1.0 + 0x1p-11, r::up, 0x3c01, nx},
        {1.0 + 0x1p-11, r::toward_zero, 0x3c00, nx},
        {-(1.0 + 0x1p-11), r::down, 0xbc01, nx},
        {1.0 + 0x3p-12, r::nearest_even, 0x3c01, nx},
        {65520.0, r::nearest_even, 0x7c00, of}, // halfway to 2^16 rounds to infinity
        {65519.0, r::nearest_even, 0x7bff, nx},
        {65520.0, r::toward_zero, 0x7bff, nx}, // not an overflow: it rounds into range
        {1e10, r::down, 0x7bff, of},
        {-1e10, r::down, 0xfc00, of},
        {-1e10, r::up, 0xfbff, of},
        {0x1p-14, r::nearest_even, 0x0400, 0},  // the smallest normal
        {0x1p-24, r::nearest_even, 0x0001, 0},  // the smallest subnormal
        {0x1p-25, r::nearest_even, 0x0000, uf}, // a tie, to even: zero
        {0x1p-25, r::up, 0x0001, uf},
        {0x3p-26, r::nearest_even, 0x0001, uf},
        {0x1p-30, r::nearest_even, 0x0000, uf},
        {-0x1p-30, r::down, 0x8001, uf},
        {0x1p-200, r::nearest_max_magnitude, 0x0000, uf},
        {5e-324, r::up, 0x0001, uf},
        // Just below the smallest normal. It rounds up to it; whether that
        // is an underflow depends on whether it would have without the
        // exponent limit, since tininess is judged after rounding.
        {0x1p-14 - 0x1p-26, r::nearest_even, 0x0400, nx},
        {0x1p-14 - 0x1p-25, r::nearest_even, 0x0400, uf},
        {0x1p-14 - 0x1p-25, r::toward_zero, 0x03ff, uf},
    };
    for (const Case& c : cases) {
        u32 flags = 0;
        EXPECT_EQ(fp::narrow16(bits(c.value), c.rm, flags), c.expected)
            << c.value << " under mode " << c.rm;
        EXPECT_EQ(flags, c.flags) << c.value << " under mode " << c.rm;
    }
    u32 flags = 0;
    EXPECT_EQ(fp::narrow16(fp::canonical_nan64, 0, flags), fp::canonical_nan16);
    EXPECT_EQ(flags, 0u);
    EXPECT_EQ(fp::narrow16(0x7ff0'0000'0000'0001, 0, flags), fp::canonical_nan16);
    EXPECT_EQ(flags, fp::flag::invalid);
    EXPECT_EQ(fp::narrow16(0xfff0'0000'0000'0000, 0, flags), 0xfc00);
}

// BEH-FP-003: NaN-boxing of half-precision values, loads, stores and moves.
TEST(Zfhmin, MovesAndConvertsThroughRegisters) {
    FpMachine m({
        load_fp(1, 1, a0, 0),     // flh f1, 0(a0)
        store_fp(1, 1, a0, 8),    // fsh f1, 8(a0)
        op_fp(0x72, 0, a1, 1, 0), // fmv.x.h a1, f1
        op_fp(0x7a, 0, 2, a2, 0), // fmv.h.x f2, a2
        op_fp(0x21, 0, 3, 1, 2),  // fcvt.d.h f3, f1
        op_fp(0x20, 0, 4, 1, 2),  // fcvt.s.h f4, f1
        op_fp(0x22, 0, 5, 6, 1),  // fcvt.h.d f5, f6
        op_fp(0x22, 0, 7, 8, 0),  // fcvt.h.s f7, f8
        op_fp(0x21, 0, 9, 10, 2), // fcvt.d.h of a value that is not boxed
    });
    m.hart.x[a0] = ram_base + 0x1000;
    m.write64(ram_base + 0x1000, 0xc100); // -2.5
    m.hart.x[a2] = 0xffff'1234'5678'3e00; // 1.5 in the low half
    m.hart.f[6] = bits(0.1);
    m.hart.f[8] = fp::box(std::bit_cast<u32>(-1024.0F));
    m.hart.f[10] = 0x0000'0000'0000'3c00;
    m.step(9);
    EXPECT_EQ(m.hart.mcause, 0u);
    EXPECT_EQ(m.hart.f[1], 0xffff'ffff'ffff'c100u);
    EXPECT_EQ(m.read64(ram_base + 0x1008), 0xc100u) << "only two bytes are stored";
    EXPECT_EQ(m.hart.x[a1], 0xffff'ffff'ffff'c100u) << "fmv.x.h sign-extends";
    EXPECT_EQ(m.hart.f[2], 0xffff'ffff'ffff'3e00u);
    EXPECT_EQ(m.hart.f[3], bits(-2.5));
    EXPECT_EQ(m.hart.f[4], fp::box(std::bit_cast<u32>(-2.5F)));
    EXPECT_EQ(m.hart.f[5], fp::box16(0x2e66)) << "0.1 to the nearest half";
    EXPECT_EQ(m.hart.f[7], fp::box16(0xe400));
    EXPECT_EQ(m.hart.f[9], fp::canonical_nan64);
}
