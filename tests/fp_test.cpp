// Floating point: the parts RISC-V defines exactly (BEH-FP-001 to BEH-FP-004).
// Nothing here asserts a best-effort item of BEH-FP-005 (VER-FP-001): no
// accrued flags from arithmetic, no NaN payloads, no rounding mode other than
// nearest-even on arithmetic.

#include "core/fp.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cfenv>
#include <cmath>
#include <limits>
#include <vector>

using namespace rv;
using mym::u32;
using mym::u64;
using mymtest::ram_base;
using mymtest::TestMachine;
namespace fp = mym::fp;

namespace {

constexpr u64 fs_initial = u64{1} << 13;

u64 bits(double value) {
    return std::bit_cast<u64>(value);
}
u32 bits(float value) {
    return std::bit_cast<u32>(value);
}

constexpr u32 f1 = 1, f2 = 2, f3 = 3;

/// A machine with the FPU on and the given program.
struct FpMachine : TestMachine {
    explicit FpMachine(std::initializer_list<u32> words) : TestMachine(words) {
        machine.write_csr(0, mym::csr::mstatus, fs_initial);
    }
};

/// What a float-to-integer conversion must produce, worked out independently
/// of the implementation with the host's own rounding functions.
struct Expected {
    u64 value;
    bool invalid;
};

Expected expected_conversion(double input, unsigned rm, bool is_signed, unsigned width) {
    const double two_to_width_minus_one = std::ldexp(1.0, static_cast<int>(width) - 1);
    const u64 top_bit = u64{1} << (width - 1);
    const u64 largest = is_signed ? top_bit - 1 : top_bit | (top_bit - 1);
    const u64 smallest = is_signed ? u64{0} - top_bit : 0;
    const auto extend = [width](u64 v) { return width == 32 ? mym::sext32(v) : v; };

    if (std::isnan(input)) {
        return {extend(largest), true};
    }
    double rounded = 0;
    switch (rm) {
    case fp::rounding::nearest_even:
        rounded = std::nearbyint(input); // the test runs in the default rounding mode
        break;
    case fp::rounding::toward_zero:
        rounded = std::trunc(input);
        break;
    case fp::rounding::down:
        rounded = std::floor(input);
        break;
    case fp::rounding::up:
        rounded = std::ceil(input);
        break;
    default:
        rounded = std::round(input); // ties away from zero
        break;
    }
    const double upper = is_signed ? two_to_width_minus_one : 2 * two_to_width_minus_one;
    const double lower = is_signed ? -two_to_width_minus_one : 0.0;
    if (rounded >= upper) {
        return {extend(largest), true};
    }
    if (rounded < lower) {
        return {extend(smallest), true};
    }
    const u64 magnitude = static_cast<u64>(std::fabs(rounded));
    return {extend(rounded < 0 ? u64{0} - magnitude : magnitude), false};
}

std::vector<double> conversion_inputs() {
    const double inf = std::numeric_limits<double>::infinity();
    std::vector<double> inputs = {
        0.0,
        std::numeric_limits<double>::denorm_min(),
        std::numeric_limits<double>::min(),
        0.25,
        0.5,
        0.75,
        1.0,
        1.5,
        2.5,
        3.5,
        1e10,
        1e300,
        4503599627370495.5, // the largest double with a fractional part
        inf,
    };
    // Every boundary of every integer type, and its neighbours.
    for (const int exponent : {31, 32, 63, 64}) {
        const double boundary = std::ldexp(1.0, exponent);
        inputs.push_back(boundary);
        inputs.push_back(std::nextafter(boundary, 0.0));
        inputs.push_back(std::nextafter(boundary, inf));
        if (exponent < 53) {
            inputs.push_back(boundary - 1);
            inputs.push_back(boundary - 0.5);
            inputs.push_back(boundary - 1.5);
            inputs.push_back(boundary + 0.5);
        }
    }
    const std::size_t count = inputs.size();
    for (std::size_t index = 0; index < count; ++index) {
        inputs.push_back(-inputs[index]);
    }
    inputs.push_back(std::numeric_limits<double>::quiet_NaN());
    inputs.push_back(std::bit_cast<double>(u64{0x7ff0'0000'0000'0001})); // signalling
    inputs.push_back(std::bit_cast<double>(u64{0xfff8'0000'0000'0000})); // negative NaN
    return inputs;
}

} // namespace

// BEH-FP-002, VER-FP-002: every conversion, every rounding mode, at the edges.
TEST(FloatingPoint, ConvertsToIntegersAsSpecified) {
    for (const double input : conversion_inputs()) {
        for (unsigned rm = 0; rm <= 4; ++rm) {
            for (const bool is_signed : {true, false}) {
                for (const unsigned width : {32u, 64u}) {
                    u32 flags = 0;
                    const u64 actual = fp::to_integer(bits(input), rm, is_signed, width, flags);
                    const Expected expected = expected_conversion(input, rm, is_signed, width);
                    EXPECT_EQ(actual, expected.value)
                        << input << " rm " << rm << (is_signed ? " signed " : " unsigned ")
                        << width;
                    EXPECT_EQ((flags & fp::flag::invalid) != 0, expected.invalid)
                        << input << " rm " << rm << (is_signed ? " signed " : " unsigned ")
                        << width;
                }
            }
        }
    }
}

// BEH-FP-002 through the instructions: fcvt.w.d, fcvt.lu.d, fcvt.w.s with
// static rounding modes.
TEST(FloatingPoint, ConversionInstructionsHonourStaticRounding) {
    const auto fcvt_from_d = [](u32 kind, u32 rm) { return op_fp(0x61, rm, a0, f1, kind); };
    struct Case {
        double input;
        u32 kind; // 0 w, 1 wu, 2 l, 3 lu
        u32 rm;
        u64 expected;
    };
    const Case cases[] = {
        {2.5, 0, 0, 2},
        {2.5, 0, 1, 2},
        {2.5, 0, 3, 3},
        {2.5, 0, 4, 3},
        {-2.5, 0, 2, static_cast<u64>(-3)},
        {-1.0, 1, 1, 0},
        {-0.5, 3, 0, 0},
        {3e9, 0, 1, 0x7fff'ffff},
        {3e9, 1, 1, mym::sext32(0xb2d0'5e00)},
        {-3e9, 0, 1, mym::sext32(0x8000'0000)},
        {1e30, 2, 1, 0x7fff'ffff'ffff'ffff},
        {1e30, 3, 1, ~u64{0}},
        {std::numeric_limits<double>::quiet_NaN(), 2, 1, 0x7fff'ffff'ffff'ffff},
        {-std::numeric_limits<double>::infinity(), 2, 1, u64{1} << 63},
    };
    for (const Case& c : cases) {
        FpMachine m({fcvt_from_d(c.kind, c.rm)});
        m.hart.f[f1] = bits(c.input);
        m.step();
        EXPECT_EQ(m.hart.x[a0], c.expected) << c.input << " kind " << c.kind << " rm " << c.rm;
    }

    FpMachine single({op_fp(0x60, 1, a0, f1, 0)}); // fcvt.w.s, toward zero
    single.hart.f[f1] = fp::box(bits(-7.9f));
    single.step();
    EXPECT_EQ(single.hart.x[a0], static_cast<u64>(-7));
}

// BEH-FP-001: nearest-even arithmetic is IEEE-correct.
TEST(FloatingPoint, RoundsToNearestEven) {
    FpMachine m({
        op_fp(0x01, 0, f3, f1, f2), // fadd.d
        op_fp(0x0d, 0, f3, f1, f2), // fdiv.d
        op_fp(0x2d, 0, f3, f2, 0),  // fsqrt.d
        op_fp(0x69, 0, f3, a0, 2),  // fcvt.d.l
        op_fp(0x00, 0, f3, f1, f2), // fadd.s
        op_fp(0x08, 0, f3, f1, f2), // fmul.s
        op_fp(0x68, 0, f3, a0, 3),  // fcvt.s.lu
        op_fp(0x20, 0, f3, f1, 1),  // fcvt.s.d
    });
    m.hart.f[f1] = bits(0.1);
    m.hart.f[f2] = bits(0.2);
    m.step();
    EXPECT_EQ(m.hart.f[f3], 0x3fd3'3333'3333'3334u);

    m.hart.f[f1] = bits(1.0);
    m.hart.f[f2] = bits(3.0);
    m.step();
    EXPECT_EQ(m.hart.f[f3], 0x3fd5'5555'5555'5555u);

    m.hart.f[f2] = bits(2.0);
    m.step();
    EXPECT_EQ(m.hart.f[f3], 0x3ff6'a09e'667f'3bcdu);

    m.hart.x[a0] = (u64{1} << 53) + 1; // a tie: rounds to even
    m.step();
    EXPECT_EQ(m.hart.f[f3], bits(9007199254740992.0));

    m.hart.f[f1] = fp::box(bits(16777216.0f));
    m.hart.f[f2] = fp::box(bits(1.0f));
    m.step();
    EXPECT_EQ(m.hart.f[f3], fp::box(bits(16777216.0f))) << "single precision, rounded once";

    m.hart.f[f1] = fp::box(bits(1.1f));
    m.hart.f[f2] = fp::box(bits(1.1f));
    m.step();
    EXPECT_EQ(m.hart.f[f3], fp::box(0x3f9a'e148u));

    m.hart.x[a0] = ~u64{0};
    m.step();
    EXPECT_EQ(m.hart.f[f3], fp::box(bits(18446744073709551616.0f)));

    m.hart.f[f1] = bits(0.1);
    m.step();
    EXPECT_EQ(m.hart.f[f3], fp::box(bits(0.1f)));
}

// BEH-FP-001, BEH-FP-005: only the rounding of a fused multiply-add is best
// effort, and only on a host without one. A result that needs no rounding is
// exact on every host.
TEST(FloatingPoint, FusedMultiplyAddIsExactWhereNothingIsRounded) {
    const auto fused = [](u32 opcode, u32 format) {
        return (f3 << 27) | (format << 25) | (f2 << 20) | (f1 << 15) | (f3 << 7) | opcode;
    };
    FpMachine m({
        fused(0x43, 0), // fmadd.s
        fused(0x47, 0), // fmsub.s
        fused(0x4b, 0), // fnmsub.s
        fused(0x4f, 0), // fnmadd.s
        fused(0x43, 1), // fmadd.d
        fused(0x4f, 1), // fnmadd.d
    });
    const float singles[] = {3.5f, 1.5f, -1.5f, -3.5f};
    for (const float expected : singles) {
        m.hart.f[f1] = fp::box(bits(1.0f));
        m.hart.f[f2] = fp::box(bits(2.5f));
        m.hart.f[f3] = fp::box(bits(1.0f));
        m.step();
        EXPECT_EQ(m.hart.f[f3], fp::box(bits(expected)));
    }
    const double doubles[] = {-12.0, 12.0};
    for (const double expected : doubles) {
        m.hart.f[f1] = bits(2.0);
        m.hart.f[f2] = bits(-5.0);
        m.hart.f[f3] = bits(-2.0);
        m.step();
        EXPECT_EQ(m.hart.f[f3], bits(expected));
    }
}

// BEH-FP-003: NaN boxing.
TEST(FloatingPoint, TreatsUnboxedSinglesAsNaN) {
    EXPECT_EQ(fp::unbox(fp::box(0x3f80'0000)), 0x3f80'0000u);
    EXPECT_EQ(fp::unbox(0x0000'0000'3f80'0000), fp::canonical_nan32);

    FpMachine m({
        op_fp(0x50, 2, a0, f1, f1), // feq.s f1, f1
        op_fp(0x70, 0, a1, f1, 0),  // fmv.x.w
        op_fp(0x78, 0, f2, a2, 0),  // fmv.w.x
    });
    m.hart.f[f1] = 0x0000'0000'bf80'0000; // -1.0f, not boxed
    m.hart.x[a2] = 0x1234'5678'4000'0000;
    m.step(3);
    EXPECT_EQ(m.hart.x[a0], 0u) << "an unboxed value is a NaN, which is not equal to itself";
    EXPECT_EQ(m.hart.x[a1], 0xffff'ffff'bf80'0000u) << "moves do not look at the boxing";
    EXPECT_EQ(m.hart.f[f2], 0xffff'ffff'4000'0000u);
}

// BEH-FP-003: comparisons.
TEST(FloatingPoint, Compares) {
    const u64 nan = fp::canonical_nan64;
    u32 flags = 0;
    EXPECT_TRUE(fp::compare(bits(1.0), bits(2.0), fp::comparison::less, flags));
    EXPECT_TRUE(fp::compare(bits(2.0), bits(2.0), fp::comparison::less_or_equal, flags));
    EXPECT_FALSE(fp::compare(bits(2.0), bits(2.0), fp::comparison::less, flags));
    EXPECT_TRUE(fp::compare(bits(0.0), bits(-0.0), fp::comparison::equal, flags));
    EXPECT_FALSE(fp::compare(bits(-0.0), bits(0.0), fp::comparison::less, flags));
    EXPECT_FALSE(fp::compare(nan, nan, fp::comparison::equal, flags));
    EXPECT_FALSE(fp::compare(nan, bits(1.0), fp::comparison::less, flags));
    EXPECT_FALSE(fp::compare(bits(1.0), nan, fp::comparison::less_or_equal, flags));
    EXPECT_TRUE(fp::compare(bits(-1.0f), bits(1.0f), fp::comparison::less, flags));
}

// BEH-FP-003: sign injection, classification, minimum and maximum of numbers.
TEST(FloatingPoint, InjectsSignsClassifiesAndSelects) {
    FpMachine m({
        op_fp(0x11, 0, f3, f1, f2), // fsgnj.d
        op_fp(0x11, 1, f3, f1, f2), // fsgnjn.d
        op_fp(0x11, 2, f3, f1, f2), // fsgnjx.d
    });
    m.hart.f[f1] = bits(-1.5);
    m.hart.f[f2] = bits(-2.0);
    m.step();
    EXPECT_EQ(m.hart.f[f3], bits(-1.5));
    m.step();
    EXPECT_EQ(m.hart.f[f3], bits(1.5));
    m.step();
    EXPECT_EQ(m.hart.f[f3], bits(1.5));

    const double inf = std::numeric_limits<double>::infinity();
    EXPECT_EQ(fp::classify(bits(-inf)), 1u << 0);
    EXPECT_EQ(fp::classify(bits(-1.0)), 1u << 1);
    EXPECT_EQ(fp::classify(bits(-std::numeric_limits<double>::denorm_min())), 1u << 2);
    EXPECT_EQ(fp::classify(bits(-0.0)), 1u << 3);
    EXPECT_EQ(fp::classify(bits(0.0)), 1u << 4);
    EXPECT_EQ(fp::classify(bits(std::numeric_limits<float>::denorm_min())), 1u << 5);
    EXPECT_EQ(fp::classify(bits(1.0f)), 1u << 6);
    EXPECT_EQ(fp::classify(bits(inf)), 1u << 7);
    EXPECT_EQ(fp::classify(u64{0x7ff0'0000'0000'0001}), 1u << 8);
    EXPECT_EQ(fp::classify(fp::canonical_nan32), 1u << 9);

    u32 flags = 0;
    EXPECT_EQ(fp::min_max(bits(-0.0), bits(0.0), false, flags), bits(-0.0));
    EXPECT_EQ(fp::min_max(bits(-0.0), bits(0.0), true, flags), bits(0.0));
    EXPECT_EQ(fp::min_max(bits(1.0), bits(-2.0), false, flags), bits(-2.0));
    EXPECT_EQ(fp::min_max(bits(1.0f), bits(-2.0f), true, flags), bits(1.0f));
    EXPECT_EQ(fp::min_max(fp::canonical_nan64, bits(3.0), true, flags), bits(3.0))
        << "a number beats a NaN";
}

// BEH-FP-004: frm and fflags hold what the guest wrote.
TEST(FloatingPoint, KeepsRoundingModeAndFlagsAsWritten) {
    FpMachine m({
        li(a0, 0x1f),
        csrw(mym::csr::fflags, a0),
        li(a0, 3),
        csrw(mym::csr::frm, a0),
        csrr(a1, mym::csr::fcsr),
        li(a0, 0x45),
        csrw(mym::csr::fcsr, a0),
        csrr(a2, mym::csr::frm),
        csrr(a3, mym::csr::fflags),
    });
    m.machine.run(1); // in one slice, then across a slice boundary
    EXPECT_EQ(m.hart.x[a1], 0x7fu);
    EXPECT_EQ(m.hart.x[a2], 2u);
    EXPECT_EQ(m.hart.x[a3], 5u);
    EXPECT_EQ(m.machine.read_csr(0, mym::csr::fcsr), 0x45u);
}

TEST(FloatingPoint, IsOffUntilEnabled) {
    TestMachine m({op_fp(0x01, 0, f3, f1, f2), csrr(a0, mym::csr::fcsr)});
    m.hart.mtvec = ram_base + 4;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::illegal_instruction);
    m.hart.mcause = 0;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::illegal_instruction);
}

TEST(FloatingPoint, WritingARegisterMarksTheStateDirty) {
    FpMachine m({op_fp(0x79, 0, f1, a0, 0)}); // fmv.d.x
    m.step();
    const u64 status = m.machine.read_csr(0, mym::csr::mstatus);
    EXPECT_EQ(status & mym::mstatus::fs, mym::mstatus::fs);
    EXPECT_NE(status & mym::mstatus::sd, 0u);
}

TEST(FloatingPoint, RejectsReservedRoundingModes) {
    for (const u32 rm : {5u, 6u}) {
        FpMachine m({op_fp(0x01, rm, f3, f1, f2)});
        m.hart.mtvec = ram_base + 0x100;
        m.step();
        EXPECT_EQ(m.hart.mcause, mym::cause::illegal_instruction) << rm;
    }
    // The dynamic mode with a reserved value in frm.
    FpMachine m({op_fp(0x01, 7, f3, f1, f2)});
    m.hart.mtvec = ram_base + 0x100;
    m.machine.write_csr(0, mym::csr::frm, 6);
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::illegal_instruction);
}

// INT-C-005: running the guest leaves the caller's floating-point environment
// alone, and the caller's does not leak into the guest.
TEST(FloatingPoint, LeavesTheCallersEnvironmentAlone) {
    FpMachine m({
        op_fp(0x0d, 0, f3, f1, f2), // fdiv.d: inexact
        spin(),
    });
    m.hart.f[f1] = bits(1.0);
    m.hart.f[f2] = bits(3.0);

    std::feclearexcept(FE_ALL_EXCEPT);
    std::feraiseexcept(FE_DIVBYZERO);
    const int raised_before = std::fetestexcept(FE_ALL_EXCEPT);
    ASSERT_EQ(raised_before & FE_INEXACT, 0) << "the guest's division will be inexact";
    ASSERT_EQ(std::fesetround(FE_UPWARD), 0);
    m.machine.run(1);
    const int rounding = std::fegetround();
    const int raised = std::fetestexcept(FE_ALL_EXCEPT);
    std::fesetround(FE_TONEAREST);
    std::feclearexcept(FE_ALL_EXCEPT);

    EXPECT_EQ(rounding, FE_UPWARD);
    EXPECT_EQ(raised, raised_before) << "neither lost nor added to";
    EXPECT_EQ(m.hart.f[f3], 0x3fd5'5555'5555'5555u) << "rounded to nearest, not upward";
}
