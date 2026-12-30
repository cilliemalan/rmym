// The interpreter: Hart::run and the instruction semantics it needs.
//
// One instruction is fetched, expanded if compressed, classified by the
// decoder (decode.hpp), and executed by a switch on what it is. Anything that
// can change which interrupt is deliverable ends
// the burst (Hart::end_burst) so that the machine re-evaluates it; the loop
// itself only compares the clock with stop_at.
#include "core/hart.hpp"

#include <bit>
#include <cmath>
#include <limits>
#include <type_traits>

#include "core/crypto.hpp"
#include "core/decode.hpp"
#include "core/fp.hpp"
#include "core/host/atomic.hpp"
#include "core/host/fma.hpp"
#include "core/host/placement.hpp"
#include "core/rvc.hpp"
#include "core/sbi.hpp"

namespace mym {

namespace {

constexpr i64 s64(u64 v) noexcept {
    return static_cast<i64>(v);
}
constexpr i32 s32(u64 v) noexcept {
    return static_cast<i32>(static_cast<u32>(v));
}
constexpr u32 low32(u64 v) noexcept {
    return static_cast<u32>(v);
}
/// The low `size` bytes of a value.
constexpr u64 low_bytes(u64 v, unsigned size) noexcept {
    return size == 8 ? v : v & ((u64{1} << (8 * size)) - 1);
}
constexpr i32 as_signed(u32 v) noexcept {
    return static_cast<i32>(v);
}
constexpr i64 as_signed(u64 v) noexcept {
    return static_cast<i64>(v);
}
/// A value loaded from memory as an integer register holds it.
constexpr u64 sign_extended(u32 v) noexcept {
    return sext32(v);
}
constexpr u64 sign_extended(u64 v) noexcept {
    return v;
}

constexpr i64 min_i64 = std::numeric_limits<i64>::min();
constexpr i32 min_i32 = std::numeric_limits<i32>::min();

constexpr u64 divide(u64 a, u64 b) noexcept {
    if (b == 0) {
        return ~u64{0};
    }
    if (s64(a) == min_i64 && s64(b) == -1) {
        return a;
    }
    return static_cast<u64>(s64(a) / s64(b));
}
constexpr u64 remainder(u64 a, u64 b) noexcept {
    if (b == 0) {
        return a;
    }
    if (s64(a) == min_i64 && s64(b) == -1) {
        return 0;
    }
    return static_cast<u64>(s64(a) % s64(b));
}
constexpr u64 divide_word(u64 a, u64 b) noexcept {
    if (s32(b) == 0) {
        return ~u64{0};
    }
    if (s32(a) == min_i32 && s32(b) == -1) {
        return sext32(a);
    }
    return sext32(static_cast<u32>(s32(a) / s32(b)));
}
constexpr u64 remainder_word(u64 a, u64 b) noexcept {
    if (s32(b) == 0) {
        return sext32(a);
    }
    if (s32(a) == min_i32 && s32(b) == -1) {
        return 0;
    }
    return sext32(static_cast<u32>(s32(a) % s32(b)));
}
constexpr u64 divide_word_unsigned(u64 a, u64 b) noexcept {
    return low32(b) == 0 ? ~u64{0} : sext32(low32(a) / low32(b));
}
constexpr u64 remainder_word_unsigned(u64 a, u64 b) noexcept {
    return low32(b) == 0 ? sext32(a) : sext32(low32(a) % low32(b));
}

/// Carry-less multiplication (Zbc): the low, high, and reversed halves.
constexpr u64 clmul(u64 a, u64 b) noexcept {
    u64 product = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
        product ^= ((b >> bit) & 1) != 0 ? a << bit : 0;
    }
    return product;
}
constexpr u64 clmulh(u64 a, u64 b) noexcept {
    u64 product = 0;
    for (unsigned bit = 1; bit < 64; ++bit) {
        product ^= ((b >> bit) & 1) != 0 ? a >> (64 - bit) : 0;
    }
    return product;
}
constexpr u64 clmulr(u64 a, u64 b) noexcept {
    u64 product = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
        product ^= ((b >> bit) & 1) != 0 ? a >> (63 - bit) : 0;
    }
    return product;
}

/// orc.b: each byte becomes all ones if it has any bit set.
constexpr u64 or_combine_bytes(u64 v) noexcept {
    u64 result = 0;
    for (unsigned shift = 0; shift < 64; shift += 8) {
        result |= ((v >> shift) & 0xff) != 0 ? u64{0xff} << shift : 0;
    }
    return result;
}

constexpr u64 reverse_bytes(u64 v) noexcept {
    v = ((v & 0x00ff'00ff'00ff'00ffu) << 8) | ((v >> 8) & 0x00ff'00ff'00ff'00ffu);
    v = ((v & 0x0000'ffff'0000'ffffu) << 16) | ((v >> 16) & 0x0000'ffff'0000'ffffu);
    return (v << 32) | (v >> 32);
}

constexpr u64 count(int n) noexcept {
    return static_cast<u64>(n);
}

template <typename Bits>
constexpr Bits inject_sign(u32 kind, Bits a, Bits b) noexcept {
    const Bits sign_bit = fp::negate(Bits{0});
    const Bits source = kind == 0   ? b
                        : kind == 1 ? static_cast<Bits>(~b)
                                    : static_cast<Bits>(a ^ b);
    return static_cast<Bits>((a & ~sign_bit) | (source & sign_bit));
}

/// The fused operations, numbered madd, msub, nmsub, nmadd.
template <typename Bits>
inline Bits fused(u32 operation, Bits a, Bits b, Bits c, u32& flags) noexcept {
    // What RISC-V defines exactly and hosts or their libraries get wrong.
    if (fp::is_invalid_product(a, b) || fp::is_signalling(a) || fp::is_signalling(b) ||
        fp::is_signalling(c)) {
        flags |= fp::flag::invalid;
    }
    if ((operation & 2) != 0) {
        a = fp::negate(a);
    }
    if ((operation & 1) != 0) {
        c = fp::negate(c);
    }
    return fp::result(host::fused_multiply_add(fp::value(a), fp::value(b), fp::value(c)));
}

/// The value of format `Bits` that a floating-point register holds.
template <typename Bits>
constexpr Bits as(u64 reg) noexcept {
    if constexpr (sizeof(Bits) == sizeof(u32)) {
        return fp::unbox(reg);
    } else {
        return reg;
    }
}
/// A value as a floating-point register holds it.
constexpr u64 reg(u32 value) noexcept {
    return fp::box(value);
}
constexpr u64 reg(u64 value) noexcept {
    return value;
}
/// A value in double precision, which holds every single-precision value.
inline u64 as_double(u32 value) noexcept {
    return fp::widen(value);
}
constexpr u64 as_double(u64 value) noexcept {
    return value;
}

} // namespace

/// Puts the host in the rounding mode an instruction asks for, if it is not
/// in it already. Returns false if the mode is not one.
inline bool Hart::begin_rounding(unsigned rm) noexcept {
    const unsigned effective = rm == fp::rounding::dynamic ? frm : rm;
    if (effective > fp::rounding::nearest_max_magnitude) {
        return false;
    }
    if (effective != frm) {
        std::fesetround(fp::host_rounding(effective));
        rounding_switched_ = true;
    }
    return true;
}

/// Puts the host back in the guest's dynamic rounding mode.
inline void Hart::end_rounding() noexcept {
    if (rounding_switched_) {
        rounding_switched_ = false;
        std::fesetround(fp::host_rounding(frm));
    }
}

// The fast paths: an access that lies within one page whose TLB entry allows
// it goes straight to host memory. Everything else takes the slow path.
//
// One comparison settles both: the tag is compared with the page of the
// access's last byte. If the access runs into the next page that is not the
// page this entry of the TLB can hold, so it does not match.

template <typename T>
inline bool Hart::load_fast(u64 address, T& value) const noexcept {
    const TlbEntry& entry = data_tlb_[(address >> platform::page_shift) % tlb_entries];
    if (entry.read_tag != ((address + (sizeof(T) - 1)) & ~(platform::page_size - 1))) {
        return false;
    }
    value = load_le<T>(host_address(address + entry.addend));
    return true;
}

template <typename T>
inline bool Hart::store_fast(u64 address, T value) const noexcept {
    const TlbEntry& entry = data_tlb_[(address >> platform::page_shift) % tlb_entries];
    if (entry.write_tag != ((address + (sizeof(T) - 1)) & ~(platform::page_size - 1))) {
        return false;
    }
    store_le<T>(host_address(address + entry.addend), value);
    return true;
}

/// Fetches the 32 bits at `address`, of which the instruction may be only the
/// first 16.
inline bool Hart::fetch_fast(u64 address, u32& instruction) const noexcept {
    const FetchTlbEntry& entry = fetch_tlb_[(address >> platform::page_shift) % tlb_entries];
    if (entry.tag != ((address + (sizeof(u32) - 1)) & ~(platform::page_size - 1))) {
        return false;
    }
    instruction = load_le<u32>(host_address(address + entry.addend));
    return true;
}

// Every instruction of A. Each has a word and a doubleword form.
#define MYM_ATOMICS(X)                                                                             \
    X(lr)                                                                                          \
    X(sc)                                                                                          \
    X(amoswap)                                                                                     \
    X(amoadd)                                                                                      \
    X(amoxor)                                                                                      \
    X(amoand)                                                                                      \
    X(amoor)                                                                                       \
    X(amomin)                                                                                      \
    X(amomax)                                                                                      \
    X(amominu)                                                                                     \
    X(amomaxu)

// The loads and stores of the integer registers: X(name, type in memory,
// whether a load sign-extends).
#define MYM_LOADS(X)                                                                               \
    X(lb, u8, true)                                                                                \
    X(lh, u16, true)                                                                               \
    X(lw, u32, true)                                                                               \
    X(ld, u64, false)                                                                              \
    X(lbu, u8, false)                                                                              \
    X(lhu, u16, false)                                                                             \
    X(lwu, u32, false)
#define MYM_STORES(X)                                                                              \
    X(sb, u8)                                                                                      \
    X(sh, u16)                                                                                     \
    X(sw, u32)                                                                                     \
    X(sd, u64)
// And of the floating-point registers: X(name, type in memory, how a loaded
// value is boxed into a register).
#define MYM_FP_LOADS(X)                                                                            \
    X(flh, u16, fp::box16)                                                                         \
    X(flw, u32, fp::box)                                                                           \
    X(fld, u64, u64)
#define MYM_FP_STORES(X)                                                                           \
    X(fsh, u16)                                                                                    \
    X(fsw, u32)                                                                                    \
    X(fsd, u64)

/// The value a load leaves in its register.
template <typename T>
constexpr u64 loaded(T value, bool is_signed) noexcept {
    return is_signed ? sext(value, 8 * sizeof(T)) : u64{value};
}

// The interpreter's loop. It executes by itself every instruction that only
// computes on registers, and a load or store that the TLB lets go straight to
// host memory. Whatever needs more than that (a slow memory access, a CSR, a
// trap, an atomic, a privileged instruction) it hands to execute_slow, and
// floating-point computation to execute_fp. Keeping those out of the loop
// keeps its state in host registers.
//
// It is compiled twice. With `Tiered` it is the interpreter of a hart that
// also runs compiled code: it returns where execution arrives somewhere that
// may have compiled code or is due some (IMP-JIT-002), which is after a jump,
// a branch backwards or a trap, and with `once` after a single instruction.
// Without, it runs to the stop point and pays for none of that.
//
// Each copy starts on a cache-line boundary, so that where the rest of the
// library puts it does not decide how fast it runs (host/placement.hpp).
template <bool Tiered>
MYM_CACHE_LINE_ALIGNED void Hart::run_loop([[maybe_unused]] bool once) {
    const u32* const compressed = compressed_table();
    const DecodeTables& tables = decode_tables();

    // The program counter and the clock are carried from one instruction to
    // the next in registers. The hart's own are kept up to date all the same,
    // for whatever a slow path wants of them, and are read again after one.
    u64 at = pc;
    u64 now = clock;
    // NOLINTNEXTLINE(misc-const-correctness): the tiered loop writes it
    [[maybe_unused]] bool leave = false;

    for (;;) {
        if (now >= stop_at.load(std::memory_order_relaxed)) {
            return;
        }
        if constexpr (Tiered) {
            if (leave) {
                return;
            }
            leave = once;
        }

        u32 raw = 0;
        if (!fetch_fast(at, raw)) [[unlikely]] {
            // A local of its own, so that `raw` need not live in memory.
            u32 fetched = 0;
            const bool fetched_it = fetch_slow(at, fetched);
            // Nothing the loop holds outlives a call: it is all read again.
            at = pc;
            now = clock;
            if (!fetched_it) {
                raise(fault_cause_, fault_address_);
                at = pc;
                now = clock;
                if constexpr (Tiered) {
                    leave = true;
                }
                continue;
            }
            raw = fetched;
        }
        u32 insn = raw;
        u64 next = at + 4;
        Op op = Op::illegal;
        // What a load or store that missed the TLB tells its slow path.
        unsigned access_size = 0;
        bool load_is_signed = false;
        if ((raw & 3) != 3) {
            insn = compressed[raw & 0xffff];
            next = at + 2;
        }

        {
            // What the fields would be, whatever the instruction turns out
            // to be: reading the registers does not wait for the decoder.
            const u32 rd = rd_of(insn);
            const u64 a = x[rs1_of(insn)];
            const u64 b = x[rs2_of(insn)];

            // No default: the compiler says which instruction has no case.
            op = classify(tables, insn);
            switch (op) {
            case Op::lui:
                x[rd] = imm_u(insn);
                break;
            case Op::auipc: // also the landing pad, which does nothing here
                x[rd] = at + imm_u(insn);
                break;
            case Op::jal:
                x[rd] = next;
                next = at + imm_j(insn);
                if constexpr (Tiered) {
                    leave = arrived(next);
                }
                break;
            case Op::jalr:
                x[rd] = next;
                next = (a + imm_i(insn)) & ~u64{1};
                if constexpr (Tiered) {
                    leave = arrived(next);
                }
                // Zicfilp: an indirect jump that is not a return (x1, x5) and
                // is not software-guarded (x7) must land on a landing pad.
                if (landing_pads_enabled()) [[unlikely]] {
                    const u32 rs1 = rs1_of(insn);
                    if (rs1 != 1 && rs1 != 5 && rs1 != 7) {
                        landing_pad_expected = true;
                        end_burst();
                    }
                }
                break;

// A branch backwards is an arrival, for the loop that has such things.
#define MYM_BRANCH(name, condition)                                                                \
    case Op::name:                                                                                 \
        next = (condition) ? at + imm_b(insn) : next;                                              \
        if constexpr (Tiered) {                                                                    \
            if (next < at) {                                                                       \
                leave = arrived(next);                                                             \
            }                                                                                      \
        }                                                                                          \
        break;
                MYM_BRANCH(beq, a == b)
                MYM_BRANCH(bne, a != b)
                MYM_BRANCH(blt, s64(a) < s64(b))
                MYM_BRANCH(bge, s64(a) >= s64(b))
                MYM_BRANCH(bltu, a < b)
                MYM_BRANCH(bgeu, a >= b)
#undef MYM_BRANCH

            case Op::addi:
                x[rd] = a + imm_i(insn);
                break;
            case Op::slti:
                x[rd] = s64(a) < s64(imm_i(insn)) ? 1 : 0;
                break;
            case Op::sltiu:
                x[rd] = a < imm_i(insn) ? 1 : 0;
                break;
            case Op::xori:
                x[rd] = a ^ imm_i(insn);
                break;
            case Op::ori:
                x[rd] = a | imm_i(insn);
                break;
            case Op::andi:
                x[rd] = a & imm_i(insn);
                break;
            case Op::slli:
                x[rd] = a << shamt_of(insn);
                break;
            case Op::srli:
                x[rd] = a >> shamt_of(insn);
                break;
            case Op::srai:
                x[rd] = static_cast<u64>(s64(a) >> shamt_of(insn));
                break;

            // For a word shift the rs2 field is the shift amount.
            case Op::addiw:
                x[rd] = sext32(a + imm_i(insn));
                break;
            case Op::slliw:
                x[rd] = sext32(low32(a) << rs2_of(insn));
                break;
            case Op::srliw:
                x[rd] = sext32(low32(a) >> rs2_of(insn));
                break;
            case Op::sraiw:
                x[rd] = sext32(static_cast<u32>(s32(a) >> rs2_of(insn)));
                break;

            case Op::add:
                x[rd] = a + b;
                break;
            case Op::sub:
                x[rd] = a - b;
                break;
            case Op::sll:
                x[rd] = a << (b & 63);
                break;
            case Op::slt:
                x[rd] = s64(a) < s64(b) ? 1 : 0;
                break;
            case Op::sltu:
                x[rd] = a < b ? 1 : 0;
                break;
            case Op::xor_:
                x[rd] = a ^ b;
                break;
            case Op::srl:
                x[rd] = a >> (b & 63);
                break;
            case Op::sra:
                x[rd] = static_cast<u64>(s64(a) >> (b & 63));
                break;
            case Op::or_:
                x[rd] = a | b;
                break;
            case Op::and_:
                x[rd] = a & b;
                break;

            case Op::addw:
                x[rd] = sext32(a + b);
                break;
            case Op::subw:
                x[rd] = sext32(a - b);
                break;
            case Op::sllw:
                x[rd] = sext32(low32(a) << (b & 31));
                break;
            case Op::srlw:
                x[rd] = sext32(low32(a) >> (b & 31));
                break;
            case Op::sraw:
                x[rd] = sext32(static_cast<u32>(s32(a) >> (b & 31)));
                break;

            // fence (and pause) and fence.i do nothing: one hart needs no
            // ordering, and code is never cached across a write
            // (IMP-INV-002).
            case Op::fence:
            case Op::fence_i:
                break;

            // M
            case Op::mul:
                x[rd] = a * b;
                break;
            case Op::mulh:
                x[rd] = mulh(a, b);
                break;
            case Op::mulhsu:
                x[rd] = mulhsu(a, b);
                break;
            case Op::mulhu:
                x[rd] = mulhu(a, b);
                break;
            case Op::div:
                x[rd] = divide(a, b);
                break;
            case Op::divu:
                x[rd] = b == 0 ? ~u64{0} : a / b;
                break;
            case Op::rem:
                x[rd] = remainder(a, b);
                break;
            case Op::remu:
                x[rd] = b == 0 ? a : a % b;
                break;
            case Op::mulw:
                x[rd] = sext32(a * b);
                break;
            case Op::divw:
                x[rd] = divide_word(a, b);
                break;
            case Op::divuw:
                x[rd] = divide_word_unsigned(a, b);
                break;
            case Op::remw:
                x[rd] = remainder_word(a, b);
                break;
            case Op::remuw:
                x[rd] = remainder_word_unsigned(a, b);
                break;

            // Zimop: a may-be-operation writes zero to rd.
            case Op::mop_r:
            case Op::mop_rr:
                x[rd] = 0;
                break;

            // Zicond
            case Op::czero_eqz:
                x[rd] = b == 0 ? 0 : a;
                break;
            case Op::czero_nez:
                x[rd] = b != 0 ? 0 : a;
                break;

            // Zba
            case Op::sh1add:
                x[rd] = (a << 1) + b;
                break;
            case Op::sh2add:
                x[rd] = (a << 2) + b;
                break;
            case Op::sh3add:
                x[rd] = (a << 3) + b;
                break;
            case Op::add_uw:
                x[rd] = low32(a) + b;
                break;
            case Op::sh1add_uw:
                x[rd] = (static_cast<u64>(low32(a)) << 1) + b;
                break;
            case Op::sh2add_uw:
                x[rd] = (static_cast<u64>(low32(a)) << 2) + b;
                break;
            case Op::sh3add_uw:
                x[rd] = (static_cast<u64>(low32(a)) << 3) + b;
                break;
            case Op::slli_uw:
                x[rd] = static_cast<u64>(low32(a)) << shamt_of(insn);
                break;

            // Zbb
            case Op::andn:
                x[rd] = a & ~b;
                break;
            case Op::orn:
                x[rd] = a | ~b;
                break;
            case Op::xnor:
                x[rd] = ~(a ^ b);
                break;
            case Op::clz:
                x[rd] = count(std::countl_zero(a));
                break;
            case Op::ctz:
                x[rd] = count(std::countr_zero(a));
                break;
            case Op::cpop:
                x[rd] = count(std::popcount(a));
                break;
            case Op::clzw:
                x[rd] = count(std::countl_zero(low32(a)));
                break;
            case Op::ctzw:
                x[rd] = count(std::countr_zero(low32(a)));
                break;
            case Op::cpopw:
                x[rd] = count(std::popcount(low32(a)));
                break;
            case Op::min:
                x[rd] = s64(a) < s64(b) ? a : b;
                break;
            case Op::minu:
                x[rd] = a < b ? a : b;
                break;
            case Op::max:
                x[rd] = s64(a) > s64(b) ? a : b;
                break;
            case Op::maxu:
                x[rd] = a > b ? a : b;
                break;
            case Op::sext_b:
                x[rd] = sext(a, 8);
                break;
            case Op::sext_h:
                x[rd] = sext(a, 16);
                break;
            case Op::rol:
                x[rd] = std::rotl(a, static_cast<int>(b & 63));
                break;
            case Op::ror:
                x[rd] = std::rotr(a, static_cast<int>(b & 63));
                break;
            case Op::rori:
                x[rd] = std::rotr(a, static_cast<int>(shamt_of(insn)));
                break;
            case Op::rolw:
                x[rd] = sext32(std::rotl(low32(a), static_cast<int>(b & 31)));
                break;
            case Op::rorw:
                x[rd] = sext32(std::rotr(low32(a), static_cast<int>(b & 31)));
                break;
            case Op::roriw:
                x[rd] = sext32(std::rotr(low32(a), static_cast<int>(rs2_of(insn))));
                break;
            case Op::rev8:
                x[rd] = reverse_bytes(a);
                break;

            // Zbs
            case Op::bclr:
                x[rd] = a & ~(u64{1} << (b & 63));
                break;
            case Op::bclri:
                x[rd] = a & ~(u64{1} << shamt_of(insn));
                break;
            case Op::bext:
                x[rd] = (a >> (b & 63)) & 1;
                break;
            case Op::bexti:
                x[rd] = (a >> shamt_of(insn)) & 1;
                break;
            case Op::binv:
                x[rd] = a ^ (u64{1} << (b & 63));
                break;
            case Op::binvi:
                x[rd] = a ^ (u64{1} << shamt_of(insn));
                break;
            case Op::bset:
                x[rd] = a | (u64{1} << (b & 63));
                break;
            case Op::bseti:
                x[rd] = a | (u64{1} << shamt_of(insn));
                break;

            // Zbkb
            case Op::pack:
                x[rd] = (b << 32) | low32(a);
                break;
            case Op::packh:
                x[rd] = ((b & 0xff) << 8) | (a & 0xff);
                break;
            case Op::packw: // of which zext.h is the case rs2 = x0
                x[rd] = sext32(((b & 0xffff) << 16) | (a & 0xffff));
                break;

#define MYM_FAST_LOAD(name, type, is_signed)                                                       \
    case Op::name: {                                                                               \
        type value{};                                                                              \
        if (!load_fast<type>(a + imm_i(insn), value)) [[unlikely]] {                               \
            access_size = sizeof(type);                                                            \
            load_is_signed = is_signed;                                                            \
            goto slow_load;                                                                        \
        }                                                                                          \
        x[rd] = loaded(value, is_signed);                                                          \
        break;                                                                                     \
    }
                MYM_LOADS(MYM_FAST_LOAD)
#undef MYM_FAST_LOAD
#define MYM_FAST_STORE(name, type)                                                                 \
    case Op::name:                                                                                 \
        if (!store_fast<type>(a + imm_s(insn), static_cast<type>(b))) [[unlikely]] {               \
            access_size = sizeof(type);                                                            \
            goto slow_store;                                                                       \
        }                                                                                          \
        break;
                MYM_STORES(MYM_FAST_STORE)
#undef MYM_FAST_STORE
#define MYM_FAST_FP_LOAD(name, type, box)                                                          \
    case Op::name: {                                                                               \
        type value{};                                                                              \
        if (!fp_enabled() || !load_fast<type>(a + imm_i(insn), value)) [[unlikely]] {              \
            goto slow;                                                                             \
        }                                                                                          \
        f[rd] = box(value);                                                                        \
        set_fp_dirty();                                                                            \
        break;                                                                                     \
    }
                MYM_FP_LOADS(MYM_FAST_FP_LOAD)
#undef MYM_FAST_FP_LOAD
#define MYM_FAST_FP_STORE(name, type)                                                              \
    case Op::name:                                                                                 \
        if (!fp_enabled() ||                                                                       \
            !store_fast<type>(a + imm_s(insn), static_cast<type>(f[rs2_of(insn)]))) [[unlikely]] { \
            goto slow;                                                                             \
        }                                                                                          \
        break;
                MYM_FP_STORES(MYM_FAST_FP_STORE)
#undef MYM_FAST_FP_STORE

#define MYM_FP_CASE(name, format, mask, match) case Op::name:
                MYM_FP_OPS(MYM_FP_CASE)
#undef MYM_FP_CASE
                execute_fp(op, insn, next);
                if constexpr (Tiered) {
                    leave = leave || pc != next;
                }
                at = pc;
                now = clock;
                continue;

            // Computation that would crowd the loop's registers.
            case Op::clmul:
            case Op::clmulr:
            case Op::clmulh:
            case Op::xperm4:
            case Op::xperm8:
            case Op::aes64es:
            case Op::aes64esm:
            case Op::aes64ds:
            case Op::aes64dsm:
            case Op::aes64ks2:
            case Op::aes64im:
            case Op::aes64ks1i:
            case Op::sha256sum0:
            case Op::sha256sum1:
            case Op::sha256sig0:
            case Op::sha256sig1:
            case Op::sha512sum0:
            case Op::sha512sum1:
            case Op::sha512sig0:
            case Op::sha512sig1:
            case Op::brev8:
            case Op::orc_b:

            case Op::illegal:
            case Op::count:
            case Op::ecall:
            case Op::ebreak:
            case Op::mret:
            case Op::sret:
            case Op::wfi:
            case Op::sfence_vma:
            case Op::wrs_nto:
            case Op::wrs_sto:
            case Op::csrrw:
            case Op::csrrs:
            case Op::csrrc:
            case Op::csrrwi:
            case Op::csrrsi:
            case Op::csrrci:
            case Op::cbo_inval:
            case Op::cbo_clean:
            case Op::cbo_flush:
            case Op::cbo_zero:
#define MYM_ATOMIC_CASE(name)                                                                      \
    case Op::name##_w:                                                                             \
    case Op::name##_d:
                MYM_ATOMICS(MYM_ATOMIC_CASE)
#undef MYM_ATOMIC_CASE
                goto slow;
            }
        }

        // Retire (IMP-SEAM-004).
        x[0] = 0;
        pc = at = next;
        clock = ++now;
        continue;

    slow_load:
        load_slowly(insn, access_size, load_is_signed, next);
        if constexpr (Tiered) {
            leave = leave || pc != next;
        }
        at = pc;
        now = clock;
        continue;
    slow_store:
        store_slowly(insn, access_size, next);
        if constexpr (Tiered) {
            leave = leave || pc != next;
        }
        at = pc;
        now = clock;
        continue;
    slow:
        execute_slow(op, insn, next);
        if constexpr (Tiered) {
            leave = leave || pc != next;
        }
        at = pc;
        now = clock;
    }
}

MYM_CACHE_LINE_ALIGNED void Hart::interpret() {
    run_loop<false>(false);
}

MYM_CACHE_LINE_ALIGNED void Hart::interpret_to_arrival() {
    run_loop<true>(false);
}

MYM_CACHE_LINE_ALIGNED void Hart::interpret_one() {
    run_loop<true>(true);
}

/// Executes the load at pc of `size` bytes into an integer register, by the
/// slow path, and retires it or takes its trap.
void Hart::load_slowly(u32 insn, unsigned size, bool is_signed, u64 next) {
    u64 value = 0;
    if (!load_slow(x[rs1_of(insn)] + imm_i(insn), size, value)) {
        raise(fault_cause_, fault_address_);
        return;
    }
    x[rd_of(insn)] = is_signed ? sext(value, 8 * size) : low_bytes(value, size);
    // Retire (IMP-SEAM-004).
    x[0] = 0;
    pc = next;
    ++clock;
}

/// The same for a store from an integer register.
void Hart::store_slowly(u32 insn, unsigned size, u64 next) {
    if (!store_slow(x[rs1_of(insn)] + imm_s(insn), size, low_bytes(x[rs2_of(insn)], size))) {
        raise(fault_cause_, fault_address_);
        return;
    }
    pc = next;
    ++clock;
}

/// Takes a trap from the instruction at pc, which retires nothing.
void Hart::raise(u64 trap_cause, u64 trap_value) noexcept {
    x[0] = 0;
    take_trap(trap_cause, trap_value);
}

/// Takes the illegal-instruction trap from the instruction at pc. mtval is
/// the instruction as it is in memory, which is fetched again for the
/// purpose: the loop does not carry it about for a trap that seldom comes.
void Hart::raise_illegal() noexcept {
    u32 bits = 0;
    peek_instruction(bits);
    raise(cause::illegal_instruction, (bits & 3) == 3 ? bits : bits & 0xffff);
}

// The body of an AMO for both widths: `memory` is what the word holds and
// `source` is rs2.
#define MYM_AMO(name, expression)                                                                  \
    case Op::name##_w:                                                                             \
        if (!atomic_update<u32>(rd, a, b,                                                          \
                                []([[maybe_unused]] u32 memory, u32 source) noexcept -> u32 {      \
                                    return expression;                                             \
                                })) {                                                              \
            goto fault;                                                                            \
        }                                                                                          \
        break;                                                                                     \
    case Op::name##_d:                                                                             \
        if (!atomic_update<u64>(rd, a, b,                                                          \
                                []([[maybe_unused]] u64 memory, u64 source) noexcept -> u64 {      \
                                    return expression;                                             \
                                })) {                                                              \
            goto fault;                                                                            \
        }                                                                                          \
        break

/// Executes the instruction at pc, already fetched and classified, that the
/// loop in run() does not execute itself, and retires it or takes its trap.
/// `next` is the address after it.
void Hart::execute_slow(Op op, u32 insn, u64 next) {
    const u64 at = pc;
    const u32 rd = rd_of(insn);
    const u32 rs1 = rs1_of(insn);
    const u32 rs2 = rs2_of(insn);
    const u64 a = x[rs1];
    const u64 b = x[rs2];
    u64 trap_cause = 0;
    u64 trap_value = 0;

    switch (op) {
    case Op::ecall:
        if (privilege == privilege::supervisor && sbi_ != nullptr) {
            // BEH-SBI-001: in kernel boot the call is answered here, and the
            // instruction retires. Firmware would have taken a trap to answer
            // it, and a trap leaves no reservation behind (BEH-ATOM-003).
            sbi_->call(*this);
            reservation_valid = false;
            break;
        }
        trap_cause = cause::user_ecall + privilege;
        trap_value = 0;
        goto trap;
    case Op::ebreak: // BEH-ARCH-006
        trap_cause = cause::breakpoint;
        trap_value = at;
        goto trap;

    case Op::mret:
    case Op::sret:
    case Op::wfi:
    case Op::sfence_vma:
    case Op::wrs_nto:
    case Op::wrs_sto:
        if (!execute_system(op, next)) {
            goto illegal;
        }
        break;

    // Zicsr. The immediate forms have their operand in the rs1 field, and
    // the set and clear forms write only if it is not zero.
    case Op::csrrw:
        if (!execute_csr(rd, csr_of(insn), CsrWrite::replace, a, true)) {
            goto illegal;
        }
        break;
    case Op::csrrs:
        if (!execute_csr(rd, csr_of(insn), CsrWrite::set, a, rs1 != 0)) {
            goto illegal;
        }
        break;
    case Op::csrrc:
        if (!execute_csr(rd, csr_of(insn), CsrWrite::clear, a, rs1 != 0)) {
            goto illegal;
        }
        break;
    case Op::csrrwi:
        if (!execute_csr(rd, csr_of(insn), CsrWrite::replace, rs1, true)) {
            goto illegal;
        }
        break;
    case Op::csrrsi:
        if (!execute_csr(rd, csr_of(insn), CsrWrite::set, rs1, rs1 != 0)) {
            goto illegal;
        }
        break;
    case Op::csrrci:
        if (!execute_csr(rd, csr_of(insn), CsrWrite::clear, rs1, rs1 != 0)) {
            goto illegal;
        }
        break;

    // A
    case Op::lr_w:
        if (!load_reserved<u32>(rd, a)) {
            goto fault;
        }
        break;
    case Op::lr_d:
        if (!load_reserved<u64>(rd, a)) {
            goto fault;
        }
        break;
    case Op::sc_w:
        if (!store_conditional<u32>(rd, a, b)) {
            goto fault;
        }
        break;
    case Op::sc_d:
        if (!store_conditional<u64>(rd, a, b)) {
            goto fault;
        }
        break;
        MYM_AMO(amoswap, source);
        MYM_AMO(amoadd, memory + source);
        MYM_AMO(amoxor, memory ^ source);
        MYM_AMO(amoand, memory & source);
        MYM_AMO(amoor, memory | source);
        MYM_AMO(amomin, as_signed(memory) < as_signed(source) ? memory : source);
        MYM_AMO(amomax, as_signed(memory) > as_signed(source) ? memory : source);
        MYM_AMO(amominu, memory < source ? memory : source);
        MYM_AMO(amomaxu, memory > source ? memory : source);

    // Zicbom and Zicboz. There is no cache: the management instructions only
    // check that they are allowed.
    case Op::cbo_inval:
        if (!envcfg_allows(envcfg::cbie)) {
            goto illegal;
        }
        if (!probe_block(a)) {
            goto fault;
        }
        break;
    case Op::cbo_clean:
    case Op::cbo_flush:
        if (!envcfg_allows(envcfg::cbcfe)) {
            goto illegal;
        }
        if (!probe_block(a)) {
            goto fault;
        }
        break;
    case Op::cbo_zero:
        if (!envcfg_allows(envcfg::cbze)) {
            goto illegal;
        }
        if (!zero_block(a)) {
            goto fault;
        }
        break;

    // Carry-less multiplication, permutation and the scalar cryptography
    // instructions (Zbc, Zbkb, Zbkx, Zknd, Zkne, Zknh), and orc.b.
    case Op::clmul:
        x[rd] = clmul(a, b);
        break;
    case Op::clmulr:
        x[rd] = clmulr(a, b);
        break;
    case Op::clmulh:
        x[rd] = clmulh(a, b);
        break;
    case Op::xperm4:
        x[rd] = crypto::permute(a, b, 4);
        break;
    case Op::xperm8:
        x[rd] = crypto::permute(a, b, 8);
        break;
    case Op::aes64es:
        x[rd] = crypto::aes64es(a, b);
        break;
    case Op::aes64esm:
        x[rd] = crypto::aes64esm(a, b);
        break;
    case Op::aes64ds:
        x[rd] = crypto::aes64ds(a, b);
        break;
    case Op::aes64dsm:
        x[rd] = crypto::aes64dsm(a, b);
        break;
    case Op::aes64ks2:
        x[rd] = crypto::aes64ks2(a, b);
        break;
    case Op::aes64im:
        x[rd] = crypto::aes64im(a);
        break;
    case Op::aes64ks1i: // the round number is the low four bits of the rs2 field
        x[rd] = crypto::aes64ks1i(a, rs2 & 15);
        break;
    case Op::sha256sum0:
        x[rd] = crypto::sha256sum0(a);
        break;
    case Op::sha256sum1:
        x[rd] = crypto::sha256sum1(a);
        break;
    case Op::sha256sig0:
        x[rd] = crypto::sha256sig0(a);
        break;
    case Op::sha256sig1:
        x[rd] = crypto::sha256sig1(a);
        break;
    case Op::sha512sum0:
        x[rd] = crypto::sha512sum0(a);
        break;
    case Op::sha512sum1:
        x[rd] = crypto::sha512sum1(a);
        break;
    case Op::sha512sig0:
        x[rd] = crypto::sha512sig0(a);
        break;
    case Op::sha512sig1:
        x[rd] = crypto::sha512sig1(a);
        break;
    case Op::brev8:
        x[rd] = crypto::reverse_bits_in_bytes(a);
        break;
    case Op::orc_b:
        x[rd] = or_combine_bytes(a);
        break;

        // The floating-point loads and stores that the loop could not make
        // directly.
#define MYM_SLOW_FP_LOAD(name, type, box)                                                          \
    case Op::name: {                                                                               \
        u64 value = 0;                                                                             \
        if (!fp_enabled()) {                                                                       \
            goto illegal;                                                                          \
        }                                                                                          \
        if (!load_slow(a + imm_i(insn), sizeof(type), value)) {                                    \
            goto fault;                                                                            \
        }                                                                                          \
        f[rd] = box(static_cast<type>(value));                                                     \
        set_fp_dirty();                                                                            \
        break;                                                                                     \
    }
        MYM_FP_LOADS(MYM_SLOW_FP_LOAD)
#undef MYM_SLOW_FP_LOAD
#define MYM_SLOW_FP_STORE(name, type)                                                              \
    case Op::name:                                                                                 \
        if (!fp_enabled()) {                                                                       \
            goto illegal;                                                                          \
        }                                                                                          \
        if (!store_slow(a + imm_s(insn), sizeof(type), static_cast<type>(f[rs2]))) {               \
            goto fault;                                                                            \
        }                                                                                          \
        break;
        MYM_FP_STORES(MYM_SLOW_FP_STORE)
#undef MYM_SLOW_FP_STORE

    default: // Op::illegal; nothing else is sent here
        goto illegal;
    }

    // Retire (IMP-SEAM-004).
    x[0] = 0;
    pc = next;
    ++clock;
    return;

illegal:
    raise_illegal();
    return;
fault:
    trap_cause = fault_cause_;
    trap_value = fault_address_;
trap:
    raise(trap_cause, trap_value);
}

/// Executes the one instruction at pc, for compiled code that has come to
/// something it leaves to the interpreter, and retires it or takes its trap.
/// What compiled code comes for most, a load or a store that missed the TLB
/// and floating point, is done directly; the rest is the loop's to do.
void Hart::execute_one() {
    u32 raw = 0;
    if (clock >= stop_at.load(std::memory_order_relaxed) || !fetch_fast(pc, raw)) {
        interpret_one();
        return;
    }
    const bool is_compressed = (raw & 3) != 3;
    const u32 insn = is_compressed ? compressed_table()[raw & 0xffff] : raw;
    const u64 next = pc + (is_compressed ? 2 : 4);
    const Op op = classify(insn);
    switch (op) {
#define MYM_ONE_LOAD(name, type, is_signed)                                                        \
    case Op::name: {                                                                               \
        type value{};                                                                              \
        if (!load_fast<type>(x[rs1_of(insn)] + imm_i(insn), value)) {                              \
            load_slowly(insn, sizeof(type), is_signed, next);                                      \
            return;                                                                                \
        }                                                                                          \
        x[rd_of(insn)] = loaded(value, is_signed);                                                 \
        break;                                                                                     \
    }
        MYM_LOADS(MYM_ONE_LOAD)
#undef MYM_ONE_LOAD
#define MYM_ONE_STORE(name, type)                                                                  \
    case Op::name:                                                                                 \
        if (!store_fast<type>(x[rs1_of(insn)] + imm_s(insn),                                       \
                              static_cast<type>(x[rs2_of(insn)]))) {                               \
            store_slowly(insn, sizeof(type), next);                                                \
            return;                                                                                \
        }                                                                                          \
        break;
        MYM_STORES(MYM_ONE_STORE)
#undef MYM_ONE_STORE
#define MYM_ONE_FP(name, format, mask, match) case Op::name:
        MYM_FP_OPS(MYM_ONE_FP)
#undef MYM_ONE_FP
        execute_fp(op, insn, next);
        return;
    default:
        interpret_one();
        return;
    }
    // Retire (IMP-SEAM-004).
    x[0] = 0;
    pc = next;
    ++clock;
}

#undef MYM_AMO
#undef MYM_ATOMICS
#undef MYM_LOADS
#undef MYM_STORES
#undef MYM_FP_LOADS
#undef MYM_FP_STORES

// --- Atomics (A) --------------------------------------------------------------

/// The RAM an atomic instruction works on, or null with the fault recorded.
/// Atomics work on RAM only: devices do not support them.
template <typename T>
T* Hart::atomic_target(u64 address, Access access, u64& physical, RamWrite& held) {
    if ((address & (sizeof(T) - 1)) != 0) {
        fault_cause_ = access == Access::read ? cause::load_misaligned : cause::store_misaligned;
        fault_address_ = address;
        return nullptr;
    }
    return reinterpret_cast<T*>(ram_for(address, sizeof(T), access, physical, held));
}

template <typename T>
bool Hart::load_reserved(u32 rd, u64 address) {
    u64 physical = 0;
    RamWrite held;
    const T* const memory = atomic_target<T>(address, Access::read, physical, held);
    if (memory == nullptr) {
        return false;
    }
    const T value = host::atomic_load(memory);
    reservation_valid = true;
    reservation_size = sizeof(T);
    reservation_address = physical;
    reservation_value = value;
    x[rd] = sign_extended(value);
    return true;
}

/// A compare-and-swap against the value the load-reserved read (ADR-0004).
/// It needs write access whether or not it goes on to store.
template <typename T>
bool Hart::store_conditional(u32 rd, u64 address, u64 source) {
    u64 physical = 0;
    RamWrite held;
    T* const memory = atomic_target<T>(address, Access::write, physical, held);
    if (memory == nullptr) {
        return false;
    }
    const T value = static_cast<T>(source);
    bool stored =
        reservation_valid && reservation_address == physical && reservation_size == sizeof(T);
    if (stored) {
        T expected = static_cast<T>(reservation_value);
        stored = host::compare_exchange(memory, expected, value);
    }
    reservation_valid = false;
    x[rd] = stored ? 0 : 1;
    if (stored && store_logging_) [[unlikely]] {
        logged_stores_.push_back(LoggedStore{address, value, sizeof(T)});
    }
    return true;
}

/// An AMO: replaces the value in memory with update(memory, source) and
/// leaves the old value in rd.
template <typename T, typename Update>
bool Hart::atomic_update(u32 rd, u64 address, u64 source, Update update) {
    u64 physical = 0;
    RamWrite held;
    T* const memory = atomic_target<T>(address, Access::write, physical, held);
    if (memory == nullptr) {
        return false;
    }
    T old = host::atomic_load(memory);
    T updated = update(old, static_cast<T>(source));
    while (!host::compare_exchange(memory, old, updated)) {
        updated = update(old, static_cast<T>(source));
    }
    x[rd] = sign_extended(old);
    if (store_logging_) [[unlikely]] {
        logged_stores_.push_back(LoggedStore{address, updated, sizeof(T)});
    }
    return true;
}

// --- Zicsr and the privileged instructions ------------------------------------

/// Executes a CSR instruction: reads the CSR into rd and, if `writes`,
/// changes it with `operand`. Returns false if the instruction is illegal:
/// the CSR does not exist, or may not be accessed that way now.
bool Hart::execute_csr(u32 rd, u32 address, CsrWrite write, u64 operand, bool writes) {
    u64 old = 0;
    if (!csr_permitted(address) || !csr_read(address, old)) {
        return false;
    }
    if (writes) {
        // Setting or clearing bits of mip works on the bit software wrote
        // for the supervisor external interrupt, not on the level of the
        // line that is ORed into it.
        const u64 base =
            address == csr::mip ? (old & ~interrupt::sei) | (mip & interrupt::sei) : old;
        const u64 updated = write == CsrWrite::replace ? operand
                            : write == CsrWrite::set   ? base | operand
                                                       : base & ~operand;
        if (!csr_write(address, updated, true)) {
            return false;
        }
    }
    x[rd] = old;
    return true;
}

/// Executes a privileged instruction. Returns false if it is illegal, which
/// is to say not allowed in the current privilege mode.
bool Hart::execute_system(Op op, u64& next) {
    const bool below_machine = privilege != privilege::machine;
    const bool in_supervisor = privilege == privilege::supervisor;
    switch (op) {
    case Op::mret: {
        if (below_machine) {
            return false;
        }
        u64 status = mstatus;
        const u32 previous = static_cast<u32>((status & mstatus::mpp) >> mstatus::mpp_shift);
        const bool expected = (status & mstatus::mpelp) != 0;
        status = (status & mstatus::mpie) != 0 ? status | mstatus::mie : status & ~mstatus::mie;
        status |= mstatus::mpie;
        status &= ~(mstatus::mpp | mstatus::mpelp);
        if (previous != privilege::machine) {
            status &= ~mstatus::mprv;
        }
        mstatus = status;
        set_privilege(previous);
        landing_pad_expected = expected && landing_pads_enabled();
        next = mepc;
        end_burst();
        return true;
    }
    case Op::sret: {
        if (privilege == privilege::user || (in_supervisor && (mstatus & mstatus::tsr) != 0)) {
            return false;
        }
        u64 status = mstatus;
        const u32 previous = (status & mstatus::spp) != 0 ? privilege::supervisor : privilege::user;
        const bool expected = (status & mstatus::spelp) != 0;
        status = (status & mstatus::spie) != 0 ? status | mstatus::sie : status & ~mstatus::sie;
        status |= mstatus::spie;
        status &= ~(mstatus::spp | mstatus::spelp | mstatus::mprv);
        mstatus = status;
        set_privilege(previous);
        landing_pad_expected = expected && landing_pads_enabled();
        next = sepc;
        end_burst();
        return true;
    }
    case Op::wfi:
        if (privilege == privilege::user || (in_supervisor && (mstatus & mstatus::tw) != 0)) {
            return false;
        }
        waiting = true;
        end_burst();
        return true;
    case Op::wrs_nto: // Zawrs: a wait that is allowed to end at once
        return !(below_machine && (mstatus & mstatus::tw) != 0);
    case Op::wrs_sto:
        return true;
    case Op::sfence_vma:
        if (privilege == privilege::user || (in_supervisor && (mstatus & mstatus::tvm) != 0)) {
            return false;
        }
        flush_tlb();
        return true;
    default:
        return false;
    }
}

// --- Floating point -----------------------------------------------------------

// An instruction of F and the same instruction of D: the body is written
// once, for a register format `Bits` that is u32 or u64.
#define MYM_FP_BOTH(name, ...)                                                                     \
    case Op::name##_s: {                                                                           \
        using Bits [[maybe_unused]] = u32;                                                         \
        __VA_ARGS__                                                                                \
    } break;                                                                                       \
    case Op::name##_d: {                                                                           \
        using Bits [[maybe_unused]] = u64;                                                         \
        __VA_ARGS__                                                                                \
    } break

/// A floating-point instruction that is not a load or a store, written once
/// for both tiers (IMP-SEAM-003) and compiled for each.
///
/// With `Retires` it is the interpreter's: it executes the instruction at pc
/// and retires it, or takes the trap if it is illegal, which is when
/// floating point is switched off or the rounding mode is not one. `next` is
/// the address after it.
///
/// Without, it is what compiled code calls for what it does not do itself:
/// the computation alone, with floating point known to be on. It touches
/// neither the program counter nor the clock, and returns false, having
/// changed nothing, if the instruction is illegal.
template <bool Retires>
bool Hart::fp_instruction(Op op, u32 insn, [[maybe_unused]] u64 next) {
    if constexpr (Retires) {
        if (!fp_enabled()) {
            raise_illegal();
            return false;
        }
    }
    const u32 rd = rd_of(insn);
    const u32 rs1 = rs1_of(insn);
    const u32 rm = funct3_of(insn);
    const unsigned effective_rm = rm == fp::rounding::dynamic ? frm : rm;
    const bool rounds = effective_rm <= fp::rounding::nearest_max_magnitude;
    const u64 a = f[rs1];
    const u64 b = f[rs2_of(insn)];
    const u64 c = f[rs3_of(insn)];
    u32 flags = 0;
    bool wrote_fp_register = true;

    switch (op) {
        // The fused operations are numbered as fused() numbers them.
        MYM_FP_BOTH(fmadd, {
            if (!begin_rounding(rm)) {
                goto illegal;
            }
            f[rd] = reg(fused<Bits>(0, as<Bits>(a), as<Bits>(b), as<Bits>(c), flags));
            end_rounding();
        });
        MYM_FP_BOTH(fmsub, {
            if (!begin_rounding(rm)) {
                goto illegal;
            }
            f[rd] = reg(fused<Bits>(1, as<Bits>(a), as<Bits>(b), as<Bits>(c), flags));
            end_rounding();
        });
        MYM_FP_BOTH(fnmsub, {
            if (!begin_rounding(rm)) {
                goto illegal;
            }
            f[rd] = reg(fused<Bits>(2, as<Bits>(a), as<Bits>(b), as<Bits>(c), flags));
            end_rounding();
        });
        MYM_FP_BOTH(fnmadd, {
            if (!begin_rounding(rm)) {
                goto illegal;
            }
            f[rd] = reg(fused<Bits>(3, as<Bits>(a), as<Bits>(b), as<Bits>(c), flags));
            end_rounding();
        });

        MYM_FP_BOTH(fadd, {
            if (!begin_rounding(rm)) {
                goto illegal;
            }
            f[rd] = reg(fp::result(fp::value(as<Bits>(a)) + fp::value(as<Bits>(b))));
            end_rounding();
        });
        MYM_FP_BOTH(fsub, {
            if (!begin_rounding(rm)) {
                goto illegal;
            }
            f[rd] = reg(fp::result(fp::value(as<Bits>(a)) - fp::value(as<Bits>(b))));
            end_rounding();
        });
        MYM_FP_BOTH(fmul, {
            if (!begin_rounding(rm)) {
                goto illegal;
            }
            f[rd] = reg(fp::result(fp::value(as<Bits>(a)) * fp::value(as<Bits>(b))));
            end_rounding();
        });
        MYM_FP_BOTH(fdiv, {
            if (!begin_rounding(rm)) {
                goto illegal;
            }
            f[rd] = reg(fp::result(fp::value(as<Bits>(a)) / fp::value(as<Bits>(b))));
            end_rounding();
        });
        MYM_FP_BOTH(fsqrt, {
            if (!begin_rounding(rm)) {
                goto illegal;
            }
            f[rd] = reg(fp::result(std::sqrt(fp::value(as<Bits>(a)))));
            end_rounding();
            // Not every host's library raises this for a signalling NaN.
            if (fp::is_signalling(as<Bits>(a))) {
                flags |= fp::flag::invalid;
            }
        });

        MYM_FP_BOTH(fsgnj, { f[rd] = reg(inject_sign<Bits>(0, as<Bits>(a), as<Bits>(b))); });
        MYM_FP_BOTH(fsgnjn, { f[rd] = reg(inject_sign<Bits>(1, as<Bits>(a), as<Bits>(b))); });
        MYM_FP_BOTH(fsgnjx, { f[rd] = reg(inject_sign<Bits>(2, as<Bits>(a), as<Bits>(b))); });

        MYM_FP_BOTH(fmin,
                    { f[rd] = reg(fp::min_max<Bits>(as<Bits>(a), as<Bits>(b), false, flags)); });
        MYM_FP_BOTH(fmax,
                    { f[rd] = reg(fp::min_max<Bits>(as<Bits>(a), as<Bits>(b), true, flags)); });
        MYM_FP_BOTH(
            fminm, { f[rd] = reg(fp::min_max_nan<Bits>(as<Bits>(a), as<Bits>(b), false, flags)); });
        MYM_FP_BOTH(fmaxm,
                    { f[rd] = reg(fp::min_max_nan<Bits>(as<Bits>(a), as<Bits>(b), true, flags)); });

        // The comparisons are numbered as fp::compare numbers them.
        MYM_FP_BOTH(fle, {
            x[rd] = fp::compare<Bits>(as<Bits>(a), as<Bits>(b), 0, flags) ? 1 : 0;
            wrote_fp_register = false;
        });
        MYM_FP_BOTH(flt, {
            x[rd] = fp::compare<Bits>(as<Bits>(a), as<Bits>(b), 1, flags) ? 1 : 0;
            wrote_fp_register = false;
        });
        MYM_FP_BOTH(feq, {
            x[rd] = fp::compare<Bits>(as<Bits>(a), as<Bits>(b), 2, flags) ? 1 : 0;
            wrote_fp_register = false;
        });
        MYM_FP_BOTH(fleq, {
            x[rd] = fp::compare_quiet<Bits>(as<Bits>(a), as<Bits>(b), 0, flags) ? 1 : 0;
            wrote_fp_register = false;
        });
        MYM_FP_BOTH(fltq, {
            x[rd] = fp::compare_quiet<Bits>(as<Bits>(a), as<Bits>(b), 1, flags) ? 1 : 0;
            wrote_fp_register = false;
        });

        // To an integer: done in integer arithmetic (IMP-INT-005).
        MYM_FP_BOTH(fcvt_w, {
            if (!rounds) {
                goto illegal;
            }
            x[rd] = fp::to_integer(as_double(as<Bits>(a)), effective_rm, true, 32, flags);
            wrote_fp_register = false;
        });
        MYM_FP_BOTH(fcvt_wu, {
            if (!rounds) {
                goto illegal;
            }
            x[rd] = fp::to_integer(as_double(as<Bits>(a)), effective_rm, false, 32, flags);
            wrote_fp_register = false;
        });
        MYM_FP_BOTH(fcvt_l, {
            if (!rounds) {
                goto illegal;
            }
            x[rd] = fp::to_integer(as_double(as<Bits>(a)), effective_rm, true, 64, flags);
            wrote_fp_register = false;
        });
        MYM_FP_BOTH(fcvt_lu, {
            if (!rounds) {
                goto illegal;
            }
            x[rd] = fp::to_integer(as_double(as<Bits>(a)), effective_rm, false, 64, flags);
            wrote_fp_register = false;
        });

        // From an integer. The names put the format first.
#define MYM_FP_FROM_INTEGER(name, Bits, expression)                                                \
    case Op::name: {                                                                               \
        if (!begin_rounding(rm)) {                                                                 \
            goto illegal;                                                                          \
        }                                                                                          \
        const u64 source = x[rs1];                                                                 \
        using Value = decltype(fp::value(Bits{})); /* NOLINT(bugprone-macro-parentheses) */        \
        f[rd] = reg(std::bit_cast<Bits>(static_cast<Value>(expression)));                          \
        end_rounding();                                                                            \
    } break
        MYM_FP_FROM_INTEGER(fcvt_s_w, u32, s32(source));
        MYM_FP_FROM_INTEGER(fcvt_d_w, u64, s32(source));
        MYM_FP_FROM_INTEGER(fcvt_s_wu, u32, low32(source));
        MYM_FP_FROM_INTEGER(fcvt_d_wu, u64, low32(source));
        MYM_FP_FROM_INTEGER(fcvt_s_l, u32, s64(source));
        MYM_FP_FROM_INTEGER(fcvt_d_l, u64, s64(source));
        MYM_FP_FROM_INTEGER(fcvt_s_lu, u32, source);
        MYM_FP_FROM_INTEGER(fcvt_d_lu, u64, source);
#undef MYM_FP_FROM_INTEGER

    case Op::fmv_x_w:
        x[rd] = sext32(a);
        wrote_fp_register = false;
        break;
    case Op::fmv_x_d:
        x[rd] = a;
        wrote_fp_register = false;
        break;
        MYM_FP_BOTH(fclass, {
            x[rd] = fp::classify<Bits>(as<Bits>(a));
            wrote_fp_register = false;
        });
    case Op::fmv_w_x:
        f[rd] = fp::box(low32(x[rs1]));
        break;
    case Op::fmv_d_x:
        f[rd] = x[rs1];
        break;

    case Op::fcvt_s_d:
        if (!begin_rounding(rm)) {
            goto illegal;
        }
        f[rd] = fp::box(fp::result(static_cast<float>(fp::value(a))));
        end_rounding();
        break;
    case Op::fcvt_d_s:
        if (!begin_rounding(rm)) {
            goto illegal;
        }
        f[rd] = fp::result(static_cast<double>(fp::value(fp::unbox(a))));
        end_rounding();
        break;

    // Zfa. For fli the rs1 field is the index of the constant, of which
    // number 1 is the smallest normal number of the format.
    case Op::fli_s:
        f[rd] = rs1 == 1
                    ? fp::box(0x0080'0000u)
                    : fp::box(fp::result(static_cast<float>(fp::value(fp::load_immediate(rs1)))));
        break;
    case Op::fli_d:
        f[rd] = rs1 == 1 ? 0x0010'0000'0000'0000u : fp::load_immediate(rs1);
        break;
        MYM_FP_BOTH(fround, {
            if (!rounds) {
                goto illegal;
            }
            f[rd] = reg(fp::round_to_integer<Bits>(as<Bits>(a), effective_rm, false, flags));
        });
        MYM_FP_BOTH(froundnx, {
            if (!rounds) {
                goto illegal;
            }
            f[rd] = reg(fp::round_to_integer<Bits>(as<Bits>(a), effective_rm, true, flags));
        });
    case Op::fcvtmod_w_d:
        x[rd] = fp::to_integer_modular(a, flags);
        wrote_fp_register = false;
        break;

    // Zfhmin. Widening from half precision is exact.
    case Op::fcvt_s_h:
        if (!rounds) {
            goto illegal;
        }
        f[rd] =
            fp::box(fp::result(static_cast<float>(fp::value(fp::widen16(fp::unbox16(a), flags)))));
        break;
    case Op::fcvt_d_h:
        if (!rounds) {
            goto illegal;
        }
        f[rd] = fp::widen16(fp::unbox16(a), flags);
        break;
    case Op::fcvt_h_s: {
        if (!rounds) {
            goto illegal;
        }
        // Widening loses whether a NaN was signalling, so say so first.
        const u32 single = fp::unbox(a);
        flags |= fp::is_signalling(single) ? fp::flag::invalid : 0;
        f[rd] = fp::box16(fp::narrow16(fp::widen(single), effective_rm, flags));
        break;
    }
    case Op::fcvt_h_d:
        if (!rounds) {
            goto illegal;
        }
        f[rd] = fp::box16(fp::narrow16(a, effective_rm, flags));
        break;
    case Op::fmv_x_h:
        x[rd] = sext(a, 16);
        wrote_fp_register = false;
        break;
    case Op::fmv_h_x:
        f[rd] = fp::box16(static_cast<u16>(x[rs1]));
        break;

    default: // not a floating-point computation
        goto illegal;
    }

    fflags |= flags;
    if (wrote_fp_register || flags != 0) {
        set_fp_dirty();
    }
    if constexpr (Retires) {
        // Retire (IMP-SEAM-004).
        x[0] = 0;
        pc = next;
        ++clock;
    }
    return true;

illegal:
    if constexpr (Retires) {
        raise_illegal();
    }
    return false;
}

void Hart::execute_fp(Op op, u32 insn, u64 next) {
    fp_instruction<true>(op, insn, next);
}

bool Hart::compute_fp(Op op, u32 insn) {
    return fp_instruction<false>(op, insn, 0);
}

#undef MYM_FP_BOTH

} // namespace mym
