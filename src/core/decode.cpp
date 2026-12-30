#include "core/decode.hpp"

#include <algorithm>
#include <exception>

namespace mym {

namespace {

// The bits of a word each table is indexed by.
constexpr u32 opcode_bits = 0x0000'707fu; // the major opcode and funct3
constexpr u32 funct7_bits = 0xfe00'0000u;
constexpr u32 rs2_bits = 0x01f0'0000u;

constexpr bool has_rounding_mode(Format format) noexcept {
    return format == Format::r_rounded || format == Format::unary_rounded ||
           format == Format::r4_rounded;
}

/// The rules of an encoding that its mask and match do not express. They
/// read funct3 and the rs2 field only, which the table builder relies on.
constexpr bool obeys_rules(Op op, u32 instruction) noexcept {
    if (has_rounding_mode(info(op).format)) {
        const u32 mode = funct3_of(instruction);
        if (mode == 5 || mode == 6) {
            return false;
        }
    }
    if (op == Op::aes64ks1i) {
        return ((instruction >> 20) & 15) <= 10;
    }
    return true;
}

/// Whether `op` has a rule that reads the rs2 field.
constexpr bool has_rs2_rule(Op op) noexcept {
    return op == Op::aes64ks1i;
}

/// Whether `op` could be a word that has `bits` in the positions `known`.
constexpr bool agrees(Op op, u32 bits, u32 known) noexcept {
    const OpInfo& candidate = info(op);
    return ((candidate.match ^ bits) & candidate.mask & known) == 0;
}

/// The entry for an instruction that the tables have narrowed down to `op`,
/// having looked at the bits `known`.
constexpr u16 settled(Op op, u32 known) noexcept {
    const bool all_looked_at = (info(op).mask & ~known) == 0;
    return static_cast<u16>(static_cast<u16>(op) | (all_looked_at ? 0 : DecodeTables::check));
}

/// A list of instructions, with room for them all.
struct Candidates {
    std::array<Op, op_count> ops;
    std::size_t count = 0;

    void add(Op op) noexcept { ops[count++] = op; }
    const Op* begin() const noexcept { return ops.data(); }
    const Op* end() const noexcept { return ops.data() + count; }
};

/// Adds a group of 32 entries to by_rs2, or finds the group it already has
/// with the same entries, and returns its number. Many groups are the same:
/// every rounding mode leads to the same instructions.
std::size_t intern(DecodeTables& tables, std::size_t& groups,
                   const std::array<u16, 32>& group) noexcept {
    for (std::size_t index = 0; index < groups; ++index) {
        if (std::equal(group.begin(), group.end(), tables.by_rs2.begin() + index * 32)) {
            return index;
        }
    }
    if (groups == DecodeTables::by_rs2_groups) {
        // The table of instructions outgrew by_rs2. Decode.* in mymtest
        // builds the tables, so this cannot go unnoticed.
        std::terminate();
    }
    std::copy(group.begin(), group.end(), tables.by_rs2.begin() + groups * 32);
    return groups++;
}

DecodeTables build_tables() noexcept {
    DecodeTables tables{}; // every entry Op::illegal
    std::size_t rs2_groups = 0;

    for (u32 key = 0; key < tables.by_opcode.size(); ++key) {
        const u32 opcode = (key & 0x7f) | ((key & 0x380) << 5);
        Candidates by_opcode;
        for (std::size_t index = 1; index < op_count; ++index) {
            const Op op = static_cast<Op>(index);
            // The rounding-mode rule is settled here, since funct3 is known.
            if (agrees(op, opcode, opcode_bits) && obeys_rules(op, opcode)) {
                by_opcode.add(op);
            }
        }
        if (by_opcode.count == 0) {
            continue;
        }
        if (by_opcode.count == 1 && (info(by_opcode.ops[0]).mask & ~opcode_bits) == 0) {
            tables.by_opcode[key] = static_cast<u16>(by_opcode.ops[0]);
            continue;
        }
        tables.by_opcode[key] = DecodeTables::more;

        for (u32 funct7 = 0; funct7 < 128; ++funct7) {
            const u32 upper = opcode | (funct7 << 25);
            Candidates by_funct7;
            for (const Op op : by_opcode) {
                if (agrees(op, upper, opcode_bits | funct7_bits)) {
                    by_funct7.add(op);
                }
            }
            if (by_funct7.count == 0) {
                continue;
            }
            u16& entry =
                tables.by_funct7[((key >> 2) & 0x1f) | ((key >> 2) & 0xe0) | (funct7 << 8)];
            const Op first = by_funct7.ops[0];
            const bool reads_rs2 = (info(first).mask & rs2_bits) != 0 || has_rs2_rule(first);
            if (by_funct7.count == 1 && !reads_rs2) {
                entry = settled(first, opcode_bits | funct7_bits);
                continue;
            }

            std::array<u16, 32> group{};
            for (u32 rs2 = 0; rs2 < group.size(); ++rs2) {
                const u32 word = upper | (rs2 << 20);
                // No word is two instructions (Decode.NoTwoInstructionsShareAnEncoding),
                // so at most one is left.
                for (const Op op : by_funct7) {
                    if (agrees(op, word, opcode_bits | funct7_bits | rs2_bits) &&
                        obeys_rules(op, word)) {
                        group[rs2] = settled(op, opcode_bits | funct7_bits | rs2_bits);
                    }
                }
            }
            entry = static_cast<u16>(DecodeTables::more | intern(tables, rs2_groups, group));
        }
    }
    return tables;
}

} // namespace

const DecodeTables& decode_tables() noexcept {
    static const DecodeTables tables = build_tables();
    return tables;
}

Op classify_reference(u32 instruction) noexcept {
    for (std::size_t index = 1; index < op_count; ++index) {
        const Op op = static_cast<Op>(index);
        if ((instruction & info(op).mask) == info(op).match && obeys_rules(op, instruction)) {
            return op;
        }
    }
    return Op::illegal;
}

Decoded decode(u32 instruction) noexcept {
    Decoded decoded;
    decoded.op = classify(instruction);
    const auto rd = static_cast<u8>(rd_of(instruction));
    const auto rs1 = static_cast<u8>(rs1_of(instruction));
    const auto rs2 = static_cast<u8>(rs2_of(instruction));
    const auto rm = static_cast<u8>(funct3_of(instruction));
    switch (info(decoded.op).format) {
    case Format::none:
        break;
    case Format::r:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        decoded.rs2 = rs2;
        break;
    case Format::unary:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        break;
    case Format::i:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        decoded.imm = static_cast<i64>(imm_i(instruction));
        break;
    case Format::shift:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        decoded.imm = shamt_of(instruction);
        break;
    case Format::shift_word:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        decoded.imm = rs2;
        break;
    case Format::s:
        decoded.rs1 = rs1;
        decoded.rs2 = rs2;
        decoded.imm = static_cast<i64>(imm_s(instruction));
        break;
    case Format::b:
        decoded.rs1 = rs1;
        decoded.rs2 = rs2;
        decoded.imm = static_cast<i64>(imm_b(instruction));
        break;
    case Format::u:
        decoded.rd = rd;
        decoded.imm = static_cast<i64>(imm_u(instruction));
        break;
    case Format::j:
        decoded.rd = rd;
        decoded.imm = static_cast<i64>(imm_j(instruction));
        break;
    case Format::csr:
    case Format::csr_immediate:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        decoded.imm = csr_of(instruction);
        break;
    case Format::r_rounded:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        decoded.rs2 = rs2;
        decoded.rm = rm;
        break;
    case Format::unary_rounded:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        decoded.rm = rm;
        break;
    case Format::r4_rounded:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        decoded.rs2 = rs2;
        decoded.rs3 = static_cast<u8>(rs3_of(instruction));
        decoded.rm = rm;
        break;
    case Format::round_number:
        decoded.rd = rd;
        decoded.rs1 = rs1;
        decoded.imm = rs2 & 15;
        break;
    case Format::constant:
        decoded.rd = rd;
        decoded.imm = rs1;
        break;
    }
    return decoded;
}

} // namespace mym
