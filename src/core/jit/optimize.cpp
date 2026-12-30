// Optimisations on the intermediate representation (IMP-JIT-010), and the
// register allocator. Both are the same for every backend.
#include <algorithm>
#include <bit>
#include <optional>

#include "core/jit/ir.hpp"

namespace mym::jit {

namespace {

constexpr u64 word(u64 value) noexcept {
    return sext32(value);
}

/// The value of `op` on two constants, for the operations worth folding:
/// those that compilers build constants and addresses from. The interpreter
/// defines what each means; the tiers are compared to show these agree
/// (IMP-SEAM-003).
std::optional<u64> fold(IrOp op, u64 a, u64 b) noexcept {
    switch (op) {
    case IrOp::add:
        return a + b;
    case IrOp::sub:
        return a - b;
    case IrOp::and_:
        return a & b;
    case IrOp::or_:
        return a | b;
    case IrOp::xor_:
        return a ^ b;
    case IrOp::shl:
        return a << (b & 63);
    case IrOp::shr:
        return a >> (b & 63);
    case IrOp::sar:
        return static_cast<u64>(static_cast<i64>(a) >> (b & 63));
    case IrOp::slt:
        return static_cast<i64>(a) < static_cast<i64>(b) ? u64{1} : u64{0};
    case IrOp::sltu:
        return a < b ? u64{1} : u64{0};
    case IrOp::addw:
        return word(a + b);
    case IrOp::subw:
        return word(a - b);
    case IrOp::shlw:
        return word(static_cast<u32>(a) << (b & 31));
    case IrOp::shrw:
        return word(static_cast<u32>(a) >> (b & 31));
    case IrOp::sarw:
        return word(static_cast<u32>(static_cast<i32>(static_cast<u32>(a)) >> (b & 31)));
    case IrOp::sh1add:
        return (a << 1) + b;
    case IrOp::sh2add:
        return (a << 2) + b;
    case IrOp::sh3add:
        return (a << 3) + b;
    case IrOp::add_uw:
        return static_cast<u32>(a) + b;
    case IrOp::shl_uw:
        return static_cast<u64>(static_cast<u32>(a)) << (b & 63);
    default:
        return std::nullopt;
    }
}

constexpr bool commutes(IrOp op) noexcept {
    return op == IrOp::add || op == IrOp::and_ || op == IrOp::or_ || op == IrOp::xor_ ||
           op == IrOp::addw || op == IrOp::mul || op == IrOp::mulw;
}

/// Whether `op` computes dst from a and b and nothing else.
constexpr bool is_binary(IrOp op) noexcept {
    return op >= IrOp::add && op <= IrOp::czero_nez;
}

constexpr bool is_unary(IrOp op) noexcept {
    return op >= IrOp::sext_b && op <= IrOp::cpopw;
}

/// The registers an instruction reads.
RegSet reads(const Insn& insn) noexcept {
    RegSet set = 0;
    const auto add = [&set](u8 reg) { set |= reg != 0 ? RegSet{1} << reg : 0; };
    switch (insn.op) {
    case IrOp::nop:
    case IrOp::set:
    case IrOp::jump:
    case IrOp::interpret:
    case IrOp::fp_binary:
        break;
    case IrOp::mov:
    case IrOp::load:
    case IrOp::load_fp:
    case IrOp::store_fp:
    case IrOp::fp_call:
    case IrOp::jump_indirect:
        add(insn.a);
        break;
    default:
        add(insn.a);
        if (!insn.b_is_imm && !is_unary(insn.op)) {
            add(insn.b);
        }
        break;
    }
    return set;
}

/// The register an instruction writes without the interpreter, or 0.
u8 written(const Insn& insn) noexcept {
    switch (insn.op) {
    case IrOp::nop:
    case IrOp::store:
    case IrOp::load_fp:
    case IrOp::store_fp:
    case IrOp::fp_binary:
    case IrOp::branch:
    case IrOp::interpret:
        return 0;
    default:
        return insn.dst;
    }
}

/// Makes `insn` a move of a constant to its destination.
void make_constant(Insn& insn, u64 value) noexcept {
    insn.op = IrOp::set;
    insn.imm = static_cast<i64>(value);
    insn.a = 0;
    insn.b = 0;
    insn.b_is_imm = false;
}

/// Folds constants through one block. What a register holds is known only
/// from the instructions of the block itself: nothing is assumed of how the
/// block was reached.
void fold_block(Block& block) noexcept {
    std::array<u64, 32> value{};
    RegSet known = 1; // x0 is zero
    const auto is_known = [&known](u8 reg) { return ((known >> reg) & 1) != 0; };

    for (Insn& insn : block.insns) {
        if (is_binary(insn.op)) {
            // A register whose value is known is as good as the constant.
            if (!insn.b_is_imm && is_known(insn.b)) {
                insn.b_is_imm = true;
                insn.imm = static_cast<i64>(value[insn.b]);
                insn.b = 0;
            }
            if (!insn.b_is_imm && is_known(insn.a) && insn.a != 0 && commutes(insn.op)) {
                insn.b_is_imm = true;
                insn.imm = static_cast<i64>(value[insn.a]);
                insn.a = insn.b;
                insn.b = 0;
            }
            if (insn.b_is_imm && is_known(insn.a)) {
                if (const auto folded = fold(insn.op, value[insn.a], static_cast<u64>(insn.imm))) {
                    make_constant(insn, *folded);
                }
            }
            // Adding, or-ing or exclusive-or-ing nothing, and shifting by
            // nothing, are moves.
            const bool identity =
                insn.b_is_imm && insn.imm == 0 &&
                (insn.op == IrOp::add || insn.op == IrOp::or_ || insn.op == IrOp::xor_ ||
                 insn.op == IrOp::sub || insn.op == IrOp::shl || insn.op == IrOp::shr ||
                 insn.op == IrOp::sar);
            if (identity) {
                insn.op = IrOp::mov;
                insn.b_is_imm = false;
            }
            const bool adds_to_zero =
                insn.a == 0 && !insn.b_is_imm &&
                (insn.op == IrOp::add || insn.op == IrOp::or_ || insn.op == IrOp::xor_);
            if (adds_to_zero) {
                insn.op = IrOp::mov;
                insn.a = insn.b;
                insn.b = 0;
            }
        }
        if (insn.op == IrOp::mov) {
            if (is_known(insn.a)) {
                make_constant(insn, value[insn.a]);
            } else if (insn.a == insn.dst) {
                insn.op = IrOp::nop;
                insn.dst = 0;
            }
        }
        if (insn.op == IrOp::branch && !insn.b_is_imm && is_known(insn.b) && insn.b != 0) {
            const i64 constant = static_cast<i64>(value[insn.b]);
            // Only what a backend can compare with directly.
            if (constant >= INT32_MIN && constant <= INT32_MAX) {
                insn.b_is_imm = true;
                insn.imm = constant;
                insn.b = 0;
            }
        }

        if (insn.op == IrOp::interpret) {
            known = 1; // it may write any register
            continue;
        }
        // A jump's destination register takes the address after it, which
        // `imm` holds.
        const u8 dst = written(insn);
        if (dst != 0) {
            const bool constant =
                insn.op == IrOp::set || insn.op == IrOp::jump || insn.op == IrOp::jump_indirect;
            if (constant) {
                known |= RegSet{1} << dst;
                value[dst] = static_cast<u64>(insn.imm);
            } else {
                known &= ~(RegSet{1} << dst);
            }
        }
    }
}

} // namespace

void optimize(Region& region) {
    for (Block& block : region.blocks) {
        fold_block(block);
    }
}

void allocate_registers(Region& region, unsigned host_registers) {
    // A register is worth a host register in proportion to how often the
    // region uses it, and a use in a loop counts for several.
    constexpr u32 loop_weight = 8;
    std::array<u32, 32> weight{};
    RegSet written_anywhere = 0;
    for (const Block& block : region.blocks) {
        const u32 each = block.in_loop ? loop_weight : 1;
        for (const Insn& insn : block.insns) {
            RegSet used = reads(insn);
            if (const u8 dst = written(insn); dst != 0) {
                used |= RegSet{1} << dst;
                written_anywhere |= RegSet{1} << dst;
            }
            for (; used != 0; used &= used - 1) {
                weight[static_cast<unsigned>(std::countr_zero(used))] += each;
            }
        }
    }

    // Holding a register costs a load where the region is entered and, if it
    // is written, a store wherever it is left: more than a single use saves.
    constexpr u32 worthwhile = 3;
    std::array<u8, 31> order{};
    for (std::size_t index = 0; index < order.size(); ++index) {
        order[index] = static_cast<u8>(index + 1);
    }
    std::stable_sort(order.begin(), order.end(),
                     [&weight](u8 left, u8 right) { return weight[left] > weight[right]; });

    region.host.fill(-1);
    region.allocated = 0;
    unsigned next = 0;
    for (const u8 reg : order) {
        if (next == host_registers || weight[reg] < worthwhile) {
            break;
        }
        region.host[reg] = static_cast<i8>(next++);
        region.allocated |= RegSet{1} << reg;
    }
    region.dirty = region.allocated & written_anywhere;
}

} // namespace mym::jit
