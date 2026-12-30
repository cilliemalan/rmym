// The interpreter: Hart::run and the instruction semantics it needs.
//
// One instruction is fetched, expanded if compressed, and executed by a switch
// on its fields. Anything that can change which interrupt is deliverable ends
// the burst (Hart::end_burst) so that the machine re-evaluates it; the loop
// itself only compares the clock with stop_at.
#include "core/hart.hpp"

#include <bit>
#include <cmath>
#include <limits>
#include <type_traits>

#include "core/crypto.hpp"
#include "core/encoding.hpp"
#include "core/fp.hpp"
#include "core/host/atomic.hpp"
#include "core/host/fma.hpp"
#include "core/rvc.hpp"

namespace mym {

namespace {

constexpr u32 rd_of(u32 instruction) noexcept {
    return (instruction >> 7) & 31;
}
constexpr u32 rs1_of(u32 instruction) noexcept {
    return (instruction >> 15) & 31;
}
constexpr u32 rs2_of(u32 instruction) noexcept {
    return (instruction >> 20) & 31;
}
constexpr u32 funct3_of(u32 instruction) noexcept {
    return (instruction >> 12) & 7;
}

constexpr u64 imm_i(u32 i) noexcept {
    return sext(i >> 20, 12);
}
constexpr u64 imm_s(u32 i) noexcept {
    return sext(((i >> 25) << 5) | ((i >> 7) & 0x1f), 12);
}
constexpr u64 imm_b(u32 i) noexcept {
    return sext(((i >> 31) << 12) | (((i >> 7) & 1) << 11) | (((i >> 25) & 0x3f) << 5) |
                    (((i >> 8) & 0xf) << 1),
                13);
}
constexpr u64 imm_u(u32 i) noexcept {
    return sext32(i & 0xffff'f000u);
}
constexpr u64 imm_j(u32 i) noexcept {
    return sext(((i >> 31) << 20) | (((i >> 12) & 0xff) << 12) | (((i >> 20) & 1) << 11) |
                    (((i >> 21) & 0x3ff) << 1),
                21);
}

constexpr i64 s64(u64 v) noexcept {
    return static_cast<i64>(v);
}
constexpr i32 s32(u64 v) noexcept {
    return static_cast<i32>(static_cast<u32>(v));
}
constexpr u32 low32(u64 v) noexcept {
    return static_cast<u32>(v);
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

/// The result of an AMO applied to the value in memory. `operation` is the
/// instruction's funct5; the caller has checked that it names an AMO.
template <typename T>
constexpr T amo_result(u32 operation, T memory, T source) noexcept {
    using Signed = std::make_signed_t<T>;
    switch (operation) {
    case 0x00:
        return static_cast<T>(memory + source);
    case 0x01:
        return source;
    case 0x04:
        return memory ^ source;
    case 0x08:
        return memory | source;
    case 0x0c:
        return memory & source;
    case 0x10:
        return static_cast<Signed>(memory) < static_cast<Signed>(source) ? memory : source;
    case 0x14:
        return static_cast<Signed>(memory) > static_cast<Signed>(source) ? memory : source;
    case 0x18:
        return memory < source ? memory : source;
    default: // 0x1c
        return memory > source ? memory : source;
    }
}

constexpr bool is_amo(u32 operation) noexcept {
    return operation == 0x00 || operation == 0x01 || (operation & 3) == 0;
}

template <typename Bits>
inline Bits arithmetic(u32 operation, Bits a, Bits b) noexcept {
    const auto x = fp::value(a);
    const auto y = fp::value(b);
    switch (operation) {
    case 0:
        return fp::result(x + y);
    case 1:
        return fp::result(x - y);
    case 2:
        return fp::result(x * y);
    default:
        return fp::result(x / y);
    }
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

} // namespace

// The fast paths: an access that lies within one page whose TLB entry allows
// it goes straight to host memory. Everything else takes the slow path.

template <typename T>
inline bool Hart::load_fast(u64 address, T& value) const noexcept {
    const u64 page_number = address >> platform::page_shift;
    const u64 offset = address & (platform::page_size - 1);
    const TlbEntry& entry = data_tlb_[page_number % tlb_entries];
    if (entry.read_tag != page_number || offset > platform::page_size - sizeof(T)) {
        return false;
    }
    value = load_le<T>(entry.page + offset);
    return true;
}

template <typename T>
inline bool Hart::store_fast(u64 address, T value) const noexcept {
    const u64 page_number = address >> platform::page_shift;
    const u64 offset = address & (platform::page_size - 1);
    const TlbEntry& entry = data_tlb_[page_number % tlb_entries];
    if (entry.write_tag != page_number || offset > platform::page_size - sizeof(T)) {
        return false;
    }
    store_le<T>(entry.page + offset, value);
    return true;
}

/// Fetches the 32 bits at `address`, of which the instruction may be only the
/// first 16.
inline bool Hart::fetch_fast(u64 address, u32& instruction) const noexcept {
    const u64 page_number = address >> platform::page_shift;
    const u64 offset = address & (platform::page_size - 1);
    const TlbEntry& entry = fetch_tlb_[page_number % tlb_entries];
    if (entry.execute_tag != page_number || offset > platform::page_size - sizeof(u32)) {
        return false;
    }
    instruction = load_le<u32>(entry.page + offset);
    return true;
}

// Loads `type` from `address` into `target`, or leaves for the fault path.
#define MYM_LOAD(type, address, target)                                                            \
    do {                                                                                           \
        type fast_value_{};                                                                        \
        if (load_fast<type>((address), fast_value_)) [[likely]] {                                  \
            (target) = fast_value_;                                                                \
        } else {                                                                                   \
            u64 slow_value_ = 0;                                                                   \
            if (!load_slow((address), sizeof(type), slow_value_)) {                                \
                goto fault;                                                                        \
            }                                                                                      \
            (target) = static_cast<type>(slow_value_);                                             \
        }                                                                                          \
    } while (false)

// Stores `value` as `type` at `address`, or leaves for the fault path.
#define MYM_STORE(type, address, value)                                                            \
    do {                                                                                           \
        if (!store_fast<type>((address), static_cast<type>(value))) [[unlikely]] {                 \
            if (!store_slow((address), sizeof(type), static_cast<type>(value))) {                  \
                goto fault;                                                                        \
            }                                                                                      \
        }                                                                                          \
    } while (false)

void Hart::run() {
    const u32* const compressed = compressed_table();

    for (;;) {
        if (clock >= stop_at.load(std::memory_order_relaxed)) {
            return;
        }

        const u64 at = pc;
        u64 next = 0;
        u32 raw = 0; // the instruction as fetched, for mtval
        u32 insn = 0;
        u64 trap_cause = 0;
        u64 trap_value = 0;

        if (!fetch_fast(at, raw)) [[unlikely]] {
            if (!fetch_slow(at, raw)) {
                goto fault;
            }
        }
        if ((raw & 3) != 3) {
            raw &= 0xffff;
            insn = compressed[raw];
            next = at + 2;
        } else {
            insn = raw;
            next = at + 4;
        }

        {
            const u32 rd = rd_of(insn);
            const u32 rs1 = rs1_of(insn);
            const u32 rs2 = rs2_of(insn);
            const u32 funct3 = funct3_of(insn);

            switch (insn & 0x7f) {
            case opcode::lui:
                x[rd] = imm_u(insn);
                break;

            case opcode::auipc: // also the landing pad, which does nothing here
                x[rd] = at + imm_u(insn);
                break;

            case opcode::jal:
                x[rd] = next;
                next = at + imm_j(insn);
                break;

            case opcode::jalr: {
                if (funct3 != 0) {
                    goto illegal;
                }
                const u64 target = (x[rs1] + imm_i(insn)) & ~u64{1};
                x[rd] = next;
                next = target;
                // Zicfilp: an indirect jump that is not a return (x1, x5) and
                // is not software-guarded (x7) must land on a landing pad.
                if (landing_pads_enabled() && rs1 != 1 && rs1 != 5 && rs1 != 7) [[unlikely]] {
                    landing_pad_expected = true;
                    end_burst();
                }
                break;
            }

            case opcode::branch: {
                const u64 a = x[rs1];
                const u64 b = x[rs2];
                bool taken = false;
                switch (funct3) {
                case 0:
                    taken = a == b;
                    break;
                case 1:
                    taken = a != b;
                    break;
                case 4:
                    taken = s64(a) < s64(b);
                    break;
                case 5:
                    taken = s64(a) >= s64(b);
                    break;
                case 6:
                    taken = a < b;
                    break;
                case 7:
                    taken = a >= b;
                    break;
                default:
                    goto illegal;
                }
                if (taken) {
                    next = at + imm_b(insn);
                }
                break;
            }

            case opcode::load: {
                const u64 address = x[rs1] + imm_i(insn);
                switch (funct3) {
                case 0: {
                    u8 value = 0;
                    MYM_LOAD(u8, address, value);
                    x[rd] = sext(value, 8);
                    break;
                }
                case 1: {
                    u16 value = 0;
                    MYM_LOAD(u16, address, value);
                    x[rd] = sext(value, 16);
                    break;
                }
                case 2: {
                    u32 value = 0;
                    MYM_LOAD(u32, address, value);
                    x[rd] = sext32(value);
                    break;
                }
                case 3:
                    MYM_LOAD(u64, address, x[rd]);
                    break;
                case 4:
                    MYM_LOAD(u8, address, x[rd]);
                    break;
                case 5:
                    MYM_LOAD(u16, address, x[rd]);
                    break;
                case 6:
                    MYM_LOAD(u32, address, x[rd]);
                    break;
                default:
                    goto illegal;
                }
                break;
            }

            case opcode::store: {
                const u64 address = x[rs1] + imm_s(insn);
                const u64 value = x[rs2];
                switch (funct3) {
                case 0:
                    MYM_STORE(u8, address, value);
                    break;
                case 1:
                    MYM_STORE(u16, address, value);
                    break;
                case 2:
                    MYM_STORE(u32, address, value);
                    break;
                case 3:
                    MYM_STORE(u64, address, value);
                    break;
                default:
                    goto illegal;
                }
                break;
            }

            case opcode::op_imm: {
                const u64 a = x[rs1];
                const u64 imm = imm_i(insn);
                const u32 shamt = (insn >> 20) & 63;
                const u32 funct6 = insn >> 26;
                switch (funct3) {
                case 0:
                    x[rd] = a + imm;
                    break;
                case 2:
                    x[rd] = s64(a) < s64(imm) ? 1 : 0;
                    break;
                case 3:
                    x[rd] = a < imm ? 1 : 0;
                    break;
                case 4:
                    x[rd] = a ^ imm;
                    break;
                case 6:
                    x[rd] = a | imm;
                    break;
                case 7:
                    x[rd] = a & imm;
                    break;
                case 1:
                    switch (funct6) {
                    case 0x00: // slli
                        x[rd] = a << shamt;
                        break;
                    case 0x0a: // bseti
                        x[rd] = a | (u64{1} << shamt);
                        break;
                    case 0x12: // bclri
                        x[rd] = a & ~(u64{1} << shamt);
                        break;
                    case 0x1a: // binvi
                        x[rd] = a ^ (u64{1} << shamt);
                        break;
                    case 0x04: // Zknh
                        switch (insn >> 20) {
                        case 0x100:
                            x[rd] = crypto::sha256sum0(a);
                            break;
                        case 0x101:
                            x[rd] = crypto::sha256sum1(a);
                            break;
                        case 0x102:
                            x[rd] = crypto::sha256sig0(a);
                            break;
                        case 0x103:
                            x[rd] = crypto::sha256sig1(a);
                            break;
                        case 0x104:
                            x[rd] = crypto::sha512sum0(a);
                            break;
                        case 0x105:
                            x[rd] = crypto::sha512sum1(a);
                            break;
                        case 0x106:
                            x[rd] = crypto::sha512sig0(a);
                            break;
                        case 0x107:
                            x[rd] = crypto::sha512sig1(a);
                            break;
                        default:
                            goto illegal;
                        }
                        break;
                    case 0x0c:                       // Zknd, Zkne
                        if ((insn >> 20) == 0x300) { // aes64im
                            x[rd] = crypto::aes64im(a);
                        } else if ((insn >> 24) == 0x31 && (shamt & 15) <= 10) { // aes64ks1i
                            x[rd] = crypto::aes64ks1i(a, shamt & 15);
                        } else {
                            goto illegal;
                        }
                        break;
                    case 0x18:
                        switch (insn >> 20) {
                        case 0x600: // clz
                            x[rd] = count(std::countl_zero(a));
                            break;
                        case 0x601: // ctz
                            x[rd] = count(std::countr_zero(a));
                            break;
                        case 0x602: // cpop
                            x[rd] = count(std::popcount(a));
                            break;
                        case 0x604: // sext.b
                            x[rd] = sext(a, 8);
                            break;
                        case 0x605: // sext.h
                            x[rd] = sext(a, 16);
                            break;
                        default:
                            goto illegal;
                        }
                        break;
                    default:
                        goto illegal;
                    }
                    break;
                default: // 5
                    switch (funct6) {
                    case 0x00: // srli
                        x[rd] = a >> shamt;
                        break;
                    case 0x10: // srai
                        x[rd] = static_cast<u64>(s64(a) >> shamt);
                        break;
                    case 0x18: // rori
                        x[rd] = std::rotr(a, static_cast<int>(shamt));
                        break;
                    case 0x12: // bexti
                        x[rd] = (a >> shamt) & 1;
                        break;
                    case 0x0a: // orc.b
                        if ((insn >> 20) != 0x287) {
                            goto illegal;
                        }
                        x[rd] = or_combine_bytes(a);
                        break;
                    case 0x1a:
                        if ((insn >> 20) == 0x6b8) { // rev8
                            x[rd] = reverse_bytes(a);
                        } else if ((insn >> 20) == 0x687) { // brev8
                            x[rd] = crypto::reverse_bits_in_bytes(a);
                        } else {
                            goto illegal;
                        }
                        break;
                    default:
                        goto illegal;
                    }
                    break;
                }
                break;
            }

            case opcode::op_imm_32: {
                const u64 a = x[rs1];
                const u32 shamt = rs2;
                const u32 funct7 = insn >> 25;
                switch (funct3) {
                case 0: // addiw
                    x[rd] = sext32(a + imm_i(insn));
                    break;
                case 1:
                    if (funct7 == 0x00) { // slliw
                        x[rd] = sext32(low32(a) << shamt);
                    } else if ((insn >> 26) == 0x02) { // slli.uw
                        x[rd] = static_cast<u64>(low32(a)) << ((insn >> 20) & 63);
                    } else if (funct7 == 0x30 && rs2 == 0) { // clzw
                        x[rd] = count(std::countl_zero(low32(a)));
                    } else if (funct7 == 0x30 && rs2 == 1) { // ctzw
                        x[rd] = count(std::countr_zero(low32(a)));
                    } else if (funct7 == 0x30 && rs2 == 2) { // cpopw
                        x[rd] = count(std::popcount(low32(a)));
                    } else {
                        goto illegal;
                    }
                    break;
                case 5:
                    if (funct7 == 0x00) { // srliw
                        x[rd] = sext32(low32(a) >> shamt);
                    } else if (funct7 == 0x20) { // sraiw
                        x[rd] = sext32(static_cast<u32>(s32(a) >> shamt));
                    } else if (funct7 == 0x30) { // roriw
                        x[rd] = sext32(std::rotr(low32(a), static_cast<int>(shamt)));
                    } else {
                        goto illegal;
                    }
                    break;
                default:
                    goto illegal;
                }
                break;
            }

            case opcode::op: {
                const u64 a = x[rs1];
                const u64 b = x[rs2];
                const u32 shamt = static_cast<u32>(b & 63);
                switch (((insn >> 25) << 3) | funct3) {
                case 0x000:
                    x[rd] = a + b;
                    break;
                case 0x001:
                    x[rd] = a << shamt;
                    break;
                case 0x002:
                    x[rd] = s64(a) < s64(b) ? 1 : 0;
                    break;
                case 0x003:
                    x[rd] = a < b ? 1 : 0;
                    break;
                case 0x004:
                    x[rd] = a ^ b;
                    break;
                case 0x005:
                    x[rd] = a >> shamt;
                    break;
                case 0x006:
                    x[rd] = a | b;
                    break;
                case 0x007:
                    x[rd] = a & b;
                    break;
                case 0x100:
                    x[rd] = a - b;
                    break;
                case 0x105:
                    x[rd] = static_cast<u64>(s64(a) >> shamt);
                    break;
                // M
                case 0x008:
                    x[rd] = a * b;
                    break;
                case 0x009:
                    x[rd] = mulh(a, b);
                    break;
                case 0x00a:
                    x[rd] = mulhsu(a, b);
                    break;
                case 0x00b:
                    x[rd] = mulhu(a, b);
                    break;
                case 0x00c:
                    x[rd] = divide(a, b);
                    break;
                case 0x00d:
                    x[rd] = b == 0 ? ~u64{0} : a / b;
                    break;
                case 0x00e:
                    x[rd] = remainder(a, b);
                    break;
                case 0x00f:
                    x[rd] = b == 0 ? a : a % b;
                    break;
                // Zba
                case 0x082:
                    x[rd] = (a << 1) + b;
                    break;
                case 0x084:
                    x[rd] = (a << 2) + b;
                    break;
                case 0x086:
                    x[rd] = (a << 3) + b;
                    break;
                // Zbb
                case 0x104:
                    x[rd] = ~(a ^ b);
                    break;
                case 0x106:
                    x[rd] = a | ~b;
                    break;
                case 0x107:
                    x[rd] = a & ~b;
                    break;
                case 0x02c:
                    x[rd] = s64(a) < s64(b) ? a : b;
                    break;
                case 0x02d:
                    x[rd] = a < b ? a : b;
                    break;
                case 0x02e:
                    x[rd] = s64(a) > s64(b) ? a : b;
                    break;
                case 0x02f:
                    x[rd] = a > b ? a : b;
                    break;
                case 0x181:
                    x[rd] = std::rotl(a, static_cast<int>(shamt));
                    break;
                case 0x185:
                    x[rd] = std::rotr(a, static_cast<int>(shamt));
                    break;
                // Zbc
                case 0x029:
                    x[rd] = clmul(a, b);
                    break;
                case 0x02a:
                    x[rd] = clmulr(a, b);
                    break;
                case 0x02b:
                    x[rd] = clmulh(a, b);
                    break;
                // Zbkb
                case 0x024: // pack
                    x[rd] = (b << 32) | low32(a);
                    break;
                case 0x027: // packh
                    x[rd] = ((b & 0xff) << 8) | (a & 0xff);
                    break;
                // Zbkx
                case 0x0a2:
                    x[rd] = crypto::permute(a, b, 4);
                    break;
                case 0x0a4:
                    x[rd] = crypto::permute(a, b, 8);
                    break;
                // Zicond
                case 0x03d: // czero.eqz
                    x[rd] = b == 0 ? 0 : a;
                    break;
                case 0x03f: // czero.nez
                    x[rd] = b != 0 ? 0 : a;
                    break;
                // Zknd, Zkne
                case 0x0c8:
                    x[rd] = crypto::aes64es(a, b);
                    break;
                case 0x0d8:
                    x[rd] = crypto::aes64esm(a, b);
                    break;
                case 0x0e8:
                    x[rd] = crypto::aes64ds(a, b);
                    break;
                case 0x0f8:
                    x[rd] = crypto::aes64dsm(a, b);
                    break;
                case 0x1f8:
                    x[rd] = crypto::aes64ks2(a, b);
                    break;
                // Zbs
                case 0x0a1:
                    x[rd] = a | (u64{1} << shamt);
                    break;
                case 0x121:
                    x[rd] = a & ~(u64{1} << shamt);
                    break;
                case 0x125:
                    x[rd] = (a >> shamt) & 1;
                    break;
                case 0x1a1:
                    x[rd] = a ^ (u64{1} << shamt);
                    break;
                default:
                    goto illegal;
                }
                break;
            }

            case opcode::op_32: {
                const u64 a = x[rs1];
                const u64 b = x[rs2];
                const u32 shamt = static_cast<u32>(b & 31);
                switch (((insn >> 25) << 3) | funct3) {
                case 0x000:
                    x[rd] = sext32(a + b);
                    break;
                case 0x001:
                    x[rd] = sext32(low32(a) << shamt);
                    break;
                case 0x005:
                    x[rd] = sext32(low32(a) >> shamt);
                    break;
                case 0x100:
                    x[rd] = sext32(a - b);
                    break;
                case 0x105:
                    x[rd] = sext32(static_cast<u32>(s32(a) >> shamt));
                    break;
                // M
                case 0x008:
                    x[rd] = sext32(a * b);
                    break;
                case 0x00c:
                    x[rd] = divide_word(a, b);
                    break;
                case 0x00d:
                    x[rd] = divide_word_unsigned(a, b);
                    break;
                case 0x00e:
                    x[rd] = remainder_word(a, b);
                    break;
                case 0x00f:
                    x[rd] = remainder_word_unsigned(a, b);
                    break;
                // Zba
                case 0x020:
                    x[rd] = low32(a) + b;
                    break;
                case 0x082:
                    x[rd] = (static_cast<u64>(low32(a)) << 1) + b;
                    break;
                case 0x084:
                    x[rd] = (static_cast<u64>(low32(a)) << 2) + b;
                    break;
                case 0x086:
                    x[rd] = (static_cast<u64>(low32(a)) << 3) + b;
                    break;
                // Zbb
                case 0x024: // packw, of which zext.h is the case rs2 = x0
                    x[rd] = sext32(((b & 0xffff) << 16) | (a & 0xffff));
                    break;
                case 0x181:
                    x[rd] = sext32(std::rotl(low32(a), static_cast<int>(shamt)));
                    break;
                case 0x185:
                    x[rd] = sext32(std::rotr(low32(a), static_cast<int>(shamt)));
                    break;
                default:
                    goto illegal;
                }
                break;
            }

            case opcode::misc_mem:
                // fence (and pause) and fence.i do nothing: one hart needs no
                // ordering, and code is never cached across a write
                // (IMP-INV-002).
                if (funct3 == 2 && rd == 0) {
                    // Zicbom and Zicboz. There is no cache: the management
                    // instructions only check that they are allowed.
                    switch (insn >> 20) {
                    case 0: // cbo.inval
                        if (!envcfg_allows(envcfg::cbie)) {
                            goto illegal;
                        }
                        if (!probe_block(x[rs1])) {
                            goto fault;
                        }
                        break;
                    case 1: // cbo.clean
                    case 2: // cbo.flush
                        if (!envcfg_allows(envcfg::cbcfe)) {
                            goto illegal;
                        }
                        if (!probe_block(x[rs1])) {
                            goto fault;
                        }
                        break;
                    case 4: // cbo.zero
                        if (!envcfg_allows(envcfg::cbze)) {
                            goto illegal;
                        }
                        if (!zero_block(x[rs1])) {
                            goto fault;
                        }
                        break;
                    default:
                        goto illegal;
                    }
                } else if (funct3 > 1) {
                    goto illegal;
                }
                break;

            case opcode::system: {
                if (funct3 == 0) {
                    if (insn == 0x0000'0073) { // ecall
                        trap_cause = cause::user_ecall + privilege;
                        trap_value = 0;
                        goto trap;
                    }
                    if (insn == 0x0010'0073) { // ebreak (BEH-ARCH-006)
                        trap_cause = cause::breakpoint;
                        trap_value = at;
                        goto trap;
                    }
                    if (!execute_system(insn, next)) {
                        goto illegal;
                    }
                    break;
                }
                if (funct3 == 4) {
                    // Zimop: mop.r.n and mop.rr.n write zero to rd.
                    const bool is_mop = (insn & 0xb3c0'0000u) == 0x81c0'0000u ||
                                        (insn & 0xb200'0000u) == 0x8200'0000u;
                    if (!is_mop) {
                        goto illegal;
                    }
                    x[rd] = 0;
                    break;
                }
                // Zicsr. The operand is rs1, or the rs1 field itself.
                const u32 address = insn >> 20;
                const u64 operand = (funct3 & 4) != 0 ? rs1 : x[rs1];
                const u32 operation = funct3 & 3;
                const bool writes = operation == 1 || rs1 != 0;
                u64 old = 0;
                if (!csr_permitted(address) || !csr_read(address, old)) {
                    goto illegal;
                }
                if (writes) {
                    // Setting or clearing bits of mip works on the bit
                    // software wrote for the supervisor external interrupt,
                    // not on the level of the line that is ORed into it.
                    const u64 base = address == csr::mip
                                         ? (old & ~interrupt::sei) | (mip & interrupt::sei)
                                         : old;
                    const u64 updated = operation == 1   ? operand
                                        : operation == 2 ? base | operand
                                                         : base & ~operand;
                    if (!csr_write(address, updated, true)) {
                        goto illegal;
                    }
                }
                x[rd] = old;
                break;
            }

            case opcode::amo: {
                const u32 operation = insn >> 27;
                const u64 address = x[rs1];
                const u64 source = x[rs2];
                if (funct3 != 2 && funct3 != 3) {
                    goto illegal;
                }
                const unsigned size = funct3 == 2 ? 4 : 8;
                const bool is_load_reserved = operation == 0x02;
                const bool is_store_conditional = operation == 0x03;
                if (is_load_reserved ? rs2 != 0 : !is_store_conditional && !is_amo(operation)) {
                    goto illegal;
                }
                if ((address & (size - 1)) != 0) {
                    trap_cause =
                        is_load_reserved ? cause::load_misaligned : cause::store_misaligned;
                    trap_value = address;
                    goto trap;
                }
                // Atomics work on RAM only; devices do not support them. A
                // store-conditional needs write access whether or not it
                // goes on to store.
                u64 physical = 0;
                u8* const memory = ram_for(
                    address, size, is_load_reserved ? Access::read : Access::write, physical);
                if (memory == nullptr) {
                    goto fault;
                }
                auto* const word = reinterpret_cast<u32*>(memory);
                auto* const doubleword = reinterpret_cast<u64*>(memory);
                u64 stored_value = 0;
                bool stored = !is_load_reserved;

                if (is_load_reserved) {
                    const u64 value =
                        size == 4 ? host::atomic_load(word) : host::atomic_load(doubleword);
                    reservation_valid = true;
                    reservation_size = size;
                    reservation_address = physical;
                    reservation_value = value;
                    x[rd] = size == 4 ? sext32(value) : value;
                } else if (is_store_conditional) {
                    // A compare-and-swap against the value the load-reserved
                    // read (ADR-0004).
                    stored = reservation_valid && reservation_address == physical &&
                             reservation_size == size;
                    if (stored && size == 4) {
                        u32 expected = low32(reservation_value);
                        stored = host::compare_exchange(word, expected, low32(source));
                    } else if (stored) {
                        u64 expected = reservation_value;
                        stored = host::compare_exchange(doubleword, expected, source);
                    }
                    reservation_valid = false;
                    stored_value = size == 4 ? low32(source) : source;
                    x[rd] = stored ? 0 : 1;
                } else if (size == 4) {
                    u32 old = host::atomic_load(word);
                    u32 updated = amo_result<u32>(operation, old, low32(source));
                    while (!host::compare_exchange(word, old, updated)) {
                        updated = amo_result<u32>(operation, old, low32(source));
                    }
                    stored_value = updated;
                    x[rd] = sext32(old);
                } else {
                    u64 old = host::atomic_load(doubleword);
                    u64 updated = amo_result<u64>(operation, old, source);
                    while (!host::compare_exchange(doubleword, old, updated)) {
                        updated = amo_result<u64>(operation, old, source);
                    }
                    stored_value = updated;
                    x[rd] = old;
                }
                if (stored && store_logging_) [[unlikely]] {
                    logged_stores_.push_back(LoggedStore{address, stored_value, size});
                }
                break;
            }

            case opcode::load_fp: {
                if (!fp_enabled()) {
                    goto illegal;
                }
                const u64 address = x[rs1] + imm_i(insn);
                if (funct3 == 1) { // flh
                    u16 value = 0;
                    MYM_LOAD(u16, address, value);
                    f[rd] = fp::box16(value);
                } else if (funct3 == 2) {
                    u32 value = 0;
                    MYM_LOAD(u32, address, value);
                    f[rd] = fp::box(value);
                } else if (funct3 == 3) {
                    MYM_LOAD(u64, address, f[rd]);
                } else {
                    goto illegal;
                }
                set_fp_dirty();
                break;
            }

            case opcode::store_fp: {
                if (!fp_enabled()) {
                    goto illegal;
                }
                const u64 address = x[rs1] + imm_s(insn);
                if (funct3 == 1) { // fsh
                    MYM_STORE(u16, address, f[rs2]);
                } else if (funct3 == 2) {
                    MYM_STORE(u32, address, f[rs2]);
                } else if (funct3 == 3) {
                    MYM_STORE(u64, address, f[rs2]);
                } else {
                    goto illegal;
                }
                break;
            }

            case opcode::madd:
            case opcode::msub:
            case opcode::nmsub:
            case opcode::nmadd:
                if (!execute_fp_fused(insn)) {
                    goto illegal;
                }
                break;

            case opcode::op_fp:
                if (!execute_fp(insn)) {
                    goto illegal;
                }
                break;

            default:
                goto illegal;
            }
        }

        // Retire (IMP-SEAM-004).
        x[0] = 0;
        pc = next;
        ++clock;
        continue;

    illegal:
        trap_cause = cause::illegal_instruction;
        trap_value = raw;
        goto trap;
    fault:
        trap_cause = fault_cause_;
        trap_value = fault_address_;
    trap:
        x[0] = 0;
        take_trap(trap_cause, trap_value);
    }
}

#undef MYM_LOAD
#undef MYM_STORE

/// Executes a privileged instruction of the SYSTEM opcode other than ecall
/// and ebreak. Returns false if it is illegal, which includes not being
/// allowed in the current privilege mode.
bool Hart::execute_system(u32 insn, u64& next) {
    const bool below_machine = privilege != privilege::machine;
    const bool in_supervisor = privilege == privilege::supervisor;
    switch (insn) {
    case 0x3020'0073: { // mret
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
    case 0x1020'0073: { // sret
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
    case 0x1050'0073: // wfi
        if (privilege == privilege::user || (in_supervisor && (mstatus & mstatus::tw) != 0)) {
            return false;
        }
        waiting = true;
        end_burst();
        return true;
    case 0x00d0'0073: // wrs.nto (Zawrs): a wait that is allowed to end at once
        return !(below_machine && (mstatus & mstatus::tw) != 0);
    case 0x01d0'0073: // wrs.sto
        return true;
    default:
        break;
    }
    if ((insn & 0xfe00'7fffu) == 0x1200'0073u) { // sfence.vma
        if (privilege == privilege::user || (in_supervisor && (mstatus & mstatus::tvm) != 0)) {
            return false;
        }
        flush_tlb();
        return true;
    }
    return false;
}

/// Executes a fused multiply-add. Returns false if the instruction is illegal.
bool Hart::execute_fp_fused(u32 insn) {
    const u32 format = (insn >> 25) & 3;
    if (!fp_enabled() || format > 1 || !begin_rounding(funct3_of(insn))) {
        return false;
    }
    const u32 operation = (insn >> 2) & 3;
    const u64 a = f[rs1_of(insn)];
    const u64 b = f[rs2_of(insn)];
    const u64 c = f[insn >> 27];
    u32 flags = 0;
    if (format == 0) {
        f[rd_of(insn)] =
            fp::box(fused<u32>(operation, fp::unbox(a), fp::unbox(b), fp::unbox(c), flags));
    } else {
        f[rd_of(insn)] = fused<u64>(operation, a, b, c, flags);
    }
    end_rounding();
    fflags |= flags;
    set_fp_dirty();
    return true;
}

/// Executes an OP-FP instruction. Returns false if it is illegal.
bool Hart::execute_fp(u32 insn) {
    const u32 rd = rd_of(insn);
    const u32 rs1 = rs1_of(insn);
    const u32 rs2 = rs2_of(insn);
    const u32 rm = funct3_of(insn);
    const u32 funct7 = insn >> 25;
    const bool is_double = (funct7 & 1) != 0;
    if (!fp_enabled() || (funct7 & 3) == 3) {
        return false;
    }
    if ((funct7 & 3) == 2) {
        return execute_fp_half(insn);
    }
    const unsigned effective_rm = rm == fp::rounding::dynamic ? frm : rm;
    const u64 a = f[rs1];
    const u64 b = f[rs2];
    u32 flags = 0;
    bool wrote_fp_register = true;

    switch (funct7 >> 2) {
    case 0x00: // fadd
    case 0x01: // fsub
    case 0x02: // fmul
    case 0x03: // fdiv
        if (!begin_rounding(rm)) {
            return false;
        }
        f[rd] = is_double ? arithmetic<u64>(funct7 >> 2, a, b)
                          : fp::box(arithmetic<u32>(funct7 >> 2, fp::unbox(a), fp::unbox(b)));
        end_rounding();
        break;

    case 0x0b: // fsqrt
        if (rs2 != 0 || !begin_rounding(rm)) {
            return false;
        }
        f[rd] = is_double ? fp::result(std::sqrt(fp::value(a)))
                          : fp::box(fp::result(std::sqrt(fp::value(fp::unbox(a)))));
        end_rounding();
        // Not every host's library raises this for a signalling NaN.
        if (is_double ? fp::is_signalling(a) : fp::is_signalling(fp::unbox(a))) {
            fflags |= fp::flag::invalid;
        }
        break;

    case 0x04: // fsgnj, fsgnjn, fsgnjx
        if (rm > 2) {
            return false;
        }
        f[rd] = is_double ? inject_sign<u64>(rm, a, b)
                          : fp::box(inject_sign<u32>(rm, fp::unbox(a), fp::unbox(b)));
        break;

    case 0x05: // fmin, fmax, and fminm, fmaxm (Zfa)
        if (rm > 3) {
            return false;
        }
        if (rm < 2) {
            f[rd] = is_double
                        ? fp::min_max<u64>(a, b, rm == 1, flags)
                        : fp::box(fp::min_max<u32>(fp::unbox(a), fp::unbox(b), rm == 1, flags));
        } else {
            f[rd] = is_double
                        ? fp::min_max_nan<u64>(a, b, rm == 3, flags)
                        : fp::box(fp::min_max_nan<u32>(fp::unbox(a), fp::unbox(b), rm == 3, flags));
        }
        break;

    case 0x08:
        if (rs2 == 4 || rs2 == 5) { // fround, froundnx (Zfa)
            if (effective_rm > fp::rounding::nearest_max_magnitude) {
                return false;
            }
            f[rd] = is_double ? fp::round_to_integer<u64>(a, effective_rm, rs2 == 5, flags)
                              : fp::box(fp::round_to_integer<u32>(fp::unbox(a), effective_rm,
                                                                  rs2 == 5, flags));
        } else if (rs2 == 2) { // fcvt.s.h, fcvt.d.h (Zfhmin): exact
            if (effective_rm > fp::rounding::nearest_max_magnitude) {
                return false;
            }
            const u64 wide = fp::widen16(fp::unbox16(a), flags);
            f[rd] = is_double ? wide : fp::box(fp::result(static_cast<float>(fp::value(wide))));
        } else { // fcvt.s.d, fcvt.d.s
            if (rs2 != (is_double ? 0u : 1u) || !begin_rounding(rm)) {
                return false;
            }
            f[rd] = is_double ? fp::result(static_cast<double>(fp::value(fp::unbox(a))))
                              : fp::box(fp::result(static_cast<float>(fp::value(a))));
            end_rounding();
        }
        break;

    case 0x14: { // fle, flt, feq, and fleq, fltq (Zfa)
        if (rm == 3 || rm > 5) {
            return false;
        }
        const bool holds =
            rm < 3
                ? (is_double ? fp::compare<u64>(a, b, rm, flags)
                             : fp::compare<u32>(fp::unbox(a), fp::unbox(b), rm, flags))
                : (is_double ? fp::compare_quiet<u64>(a, b, rm - 4, flags)
                             : fp::compare_quiet<u32>(fp::unbox(a), fp::unbox(b), rm - 4, flags));
        x[rd] = holds ? 1 : 0;
        wrote_fp_register = false;
        break;
    }

    case 0x18: { // fcvt.w, fcvt.wu, fcvt.l, fcvt.lu from floating point
        if (rs2 == 8 && is_double && rm == fp::rounding::toward_zero) { // fcvtmod.w.d (Zfa)
            x[rd] = fp::to_integer_modular(a, flags);
            wrote_fp_register = false;
            break;
        }
        if (rs2 > 3 || effective_rm > fp::rounding::nearest_max_magnitude) {
            return false;
        }
        const u64 source = is_double ? a : fp::widen(fp::unbox(a));
        x[rd] =
            fp::to_integer(source, effective_rm, (rs2 & 1) == 0, (rs2 & 2) != 0 ? 64 : 32, flags);
        wrote_fp_register = false;
        break;
    }

    case 0x1a: { // fcvt from w, wu, l, lu
        if (rs2 > 3 || !begin_rounding(rm)) {
            return false;
        }
        const u64 source = x[rs1];
        if (is_double) {
            const double converted = rs2 == 0   ? static_cast<double>(s32(source))
                                     : rs2 == 1 ? static_cast<double>(low32(source))
                                     : rs2 == 2 ? static_cast<double>(s64(source))
                                                : static_cast<double>(source);
            f[rd] = std::bit_cast<u64>(converted);
        } else {
            const float converted = rs2 == 0   ? static_cast<float>(s32(source))
                                    : rs2 == 1 ? static_cast<float>(low32(source))
                                    : rs2 == 2 ? static_cast<float>(s64(source))
                                               : static_cast<float>(source);
            f[rd] = fp::box(std::bit_cast<u32>(converted));
        }
        end_rounding();
        break;
    }

    case 0x1c: // fmv.x.w, fmv.x.d, fclass
        if (rs2 != 0 || rm > 1) {
            return false;
        }
        if (rm == 0) {
            x[rd] = is_double ? a : sext32(a);
        } else {
            x[rd] = is_double ? fp::classify<u64>(a) : fp::classify<u32>(fp::unbox(a));
        }
        wrote_fp_register = false;
        break;

    case 0x1e: // fmv.w.x, fmv.d.x, and fli (Zfa)
        if (rs2 > 1 || rm != 0) {
            return false;
        }
        if (rs2 == 0) {
            f[rd] = is_double ? x[rs1] : fp::box(low32(x[rs1]));
        } else if (rs1 == 1) { // the smallest normal number of the format
            f[rd] = is_double ? 0x0010'0000'0000'0000u : fp::box(0x0080'0000u);
        } else {
            const u64 constant = fp::load_immediate(rs1);
            f[rd] =
                is_double ? constant : fp::box(fp::result(static_cast<float>(fp::value(constant))));
        }
        break;

    default:
        return false;
    }

    fflags |= flags;
    if (wrote_fp_register || flags != 0) {
        set_fp_dirty();
    }
    return true;
}

/// Executes an OP-FP instruction of the half-precision format, of which
/// Zfhmin has the conversions and the moves. Returns false if it is illegal.
bool Hart::execute_fp_half(u32 insn) {
    const u32 rd = rd_of(insn);
    const u32 rs1 = rs1_of(insn);
    const u32 rs2 = rs2_of(insn);
    const u32 rm = funct3_of(insn);
    const unsigned effective_rm = rm == fp::rounding::dynamic ? frm : rm;
    u32 flags = 0;

    switch (insn >> 27) {
    case 0x08: { // fcvt.h.s, fcvt.h.d
        if (rs2 > 1 || effective_rm > fp::rounding::nearest_max_magnitude) {
            return false;
        }
        const u32 single = fp::unbox(f[rs1]);
        u64 source = f[rs1];
        if (rs2 == 0) {
            // Widening loses whether a NaN was signalling, so say so first.
            flags |= fp::is_signalling(single) ? fp::flag::invalid : 0;
            source = fp::widen(single);
        }
        f[rd] = fp::box16(fp::narrow16(source, effective_rm, flags));
        break;
    }
    case 0x1c: // fmv.x.h
        if (rs2 != 0 || rm != 0) {
            return false;
        }
        x[rd] = sext(f[rs1], 16);
        fflags |= flags;
        return true;
    case 0x1e: // fmv.h.x
        if (rs2 != 0 || rm != 0) {
            return false;
        }
        f[rd] = fp::box16(static_cast<u16>(x[rs1]));
        break;
    default:
        return false;
    }
    fflags |= flags;
    set_fp_dirty();
    return true;
}

} // namespace mym
