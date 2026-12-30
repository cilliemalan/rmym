// The JIT's front end: finds the instructions of a region and lowers them to
// the intermediate representation. It reads nothing but the bytes of one page,
// which are whatever a guest put there, so it trusts none of them: every
// offset it follows is checked against the page (BEH-SEC-001).
#include <algorithm>
#include <bitset>

#include "core/decode.hpp"
#include "core/jit/ir.hpp"
#include "core/rvc.hpp"

namespace mym::jit {

namespace {

constexpr u32 page_size = static_cast<u32>(platform::page_size);
/// The last offset the interpreter fetches from without its slow path: an
/// instruction further on is left to it, so that both tiers consult the
/// page tables at the same moments.
constexpr u32 last_fetch_offset = page_size - 4;

/// How an instruction ends, or does not end, the block it is in.
enum class Flow : u8 {
    /// Goes on to the next instruction.
    straight,
    /// A conditional branch.
    branch,
    /// A jump to a known address.
    jump,
    /// Goes somewhere not known until it runs, or traps.
    away,
    /// Interpreted, and then goes on to the next instruction.
    interpreted,
};

/// One instruction found in the page.
struct Scanned {
    /// The instruction, expanded if it was compressed.
    u32 word;
    Op op;
    u8 length;
    Flow flow;
};

/// What building a region needs room for: an entry for every place in a page
/// an instruction can start. It is large and mostly unused, so a thread
/// keeps one, and what is in it means something only where `present` and
/// `leader` say so.
struct Workspace {
    std::array<Scanned, page_size / 2> scanned;
    std::array<i32, page_size / 2> block_of;
};

constexpr bool in_set(u32 rs1) noexcept {
    return rs1 == 1 || rs1 == 5 || rs1 == 7;
}

/// The operation an instruction that computes on integer registers lowers
/// to, if the IR has one for it.
struct Lowering {
    IrOp op = IrOp::nop;
    /// The second operand is the instruction's immediate.
    bool immediate = false;
    /// It has one register operand only.
    bool unary = false;
    bool found = false;
};

constexpr Lowering binary(IrOp op) noexcept {
    return Lowering{op, false, false, true};
}
constexpr Lowering with_immediate(IrOp op) noexcept {
    return Lowering{op, true, false, true};
}
constexpr Lowering unary(IrOp op) noexcept {
    return Lowering{op, false, true, true};
}

constexpr Lowering lowering_of(Op op) noexcept {
    switch (op) {
    case Op::addi:
        return with_immediate(IrOp::add);
    case Op::slti:
        return with_immediate(IrOp::slt);
    case Op::sltiu:
        return with_immediate(IrOp::sltu);
    case Op::xori:
        return with_immediate(IrOp::xor_);
    case Op::ori:
        return with_immediate(IrOp::or_);
    case Op::andi:
        return with_immediate(IrOp::and_);
    case Op::slli:
        return with_immediate(IrOp::shl);
    case Op::srli:
        return with_immediate(IrOp::shr);
    case Op::srai:
        return with_immediate(IrOp::sar);
    case Op::addiw:
        return with_immediate(IrOp::addw);
    case Op::slliw:
        return with_immediate(IrOp::shlw);
    case Op::srliw:
        return with_immediate(IrOp::shrw);
    case Op::sraiw:
        return with_immediate(IrOp::sarw);
    case Op::add:
        return binary(IrOp::add);
    case Op::sub:
        return binary(IrOp::sub);
    case Op::sll:
        return binary(IrOp::shl);
    case Op::slt:
        return binary(IrOp::slt);
    case Op::sltu:
        return binary(IrOp::sltu);
    case Op::xor_:
        return binary(IrOp::xor_);
    case Op::srl:
        return binary(IrOp::shr);
    case Op::sra:
        return binary(IrOp::sar);
    case Op::or_:
        return binary(IrOp::or_);
    case Op::and_:
        return binary(IrOp::and_);
    case Op::addw:
        return binary(IrOp::addw);
    case Op::subw:
        return binary(IrOp::subw);
    case Op::sllw:
        return binary(IrOp::shlw);
    case Op::srlw:
        return binary(IrOp::shrw);
    case Op::sraw:
        return binary(IrOp::sarw);
    case Op::mul:
        return binary(IrOp::mul);
    case Op::mulh:
        return binary(IrOp::mulh);
    case Op::mulhsu:
        return binary(IrOp::mulhsu);
    case Op::mulhu:
        return binary(IrOp::mulhu);
    case Op::div:
        return binary(IrOp::div);
    case Op::divu:
        return binary(IrOp::divu);
    case Op::rem:
        return binary(IrOp::rem);
    case Op::remu:
        return binary(IrOp::remu);
    case Op::mulw:
        return binary(IrOp::mulw);
    case Op::divw:
        return binary(IrOp::divw);
    case Op::divuw:
        return binary(IrOp::divuw);
    case Op::remw:
        return binary(IrOp::remw);
    case Op::remuw:
        return binary(IrOp::remuw);
    case Op::czero_eqz:
        return binary(IrOp::czero_eqz);
    case Op::czero_nez:
        return binary(IrOp::czero_nez);
    case Op::sh1add:
        return binary(IrOp::sh1add);
    case Op::sh2add:
        return binary(IrOp::sh2add);
    case Op::sh3add:
        return binary(IrOp::sh3add);
    case Op::add_uw:
        return binary(IrOp::add_uw);
    case Op::sh1add_uw:
        return binary(IrOp::sh1add_uw);
    case Op::sh2add_uw:
        return binary(IrOp::sh2add_uw);
    case Op::sh3add_uw:
        return binary(IrOp::sh3add_uw);
    case Op::slli_uw:
        return with_immediate(IrOp::shl_uw);
    case Op::andn:
        return binary(IrOp::andn);
    case Op::orn:
        return binary(IrOp::orn);
    case Op::xnor:
        return binary(IrOp::xnor);
    case Op::min:
        return binary(IrOp::min);
    case Op::minu:
        return binary(IrOp::minu);
    case Op::max:
        return binary(IrOp::max);
    case Op::maxu:
        return binary(IrOp::maxu);
    case Op::rol:
        return binary(IrOp::rol);
    case Op::ror:
        return binary(IrOp::ror);
    case Op::rori:
        return with_immediate(IrOp::ror);
    case Op::rolw:
        return binary(IrOp::rolw);
    case Op::rorw:
        return binary(IrOp::rorw);
    case Op::roriw:
        return with_immediate(IrOp::rorw);
    case Op::bclr:
        return binary(IrOp::bclr);
    case Op::bclri:
        return with_immediate(IrOp::bclr);
    case Op::bext:
        return binary(IrOp::bext);
    case Op::bexti:
        return with_immediate(IrOp::bext);
    case Op::binv:
        return binary(IrOp::binv);
    case Op::binvi:
        return with_immediate(IrOp::binv);
    case Op::bset:
        return binary(IrOp::bset);
    case Op::bseti:
        return with_immediate(IrOp::bset);
    case Op::sext_b:
        return unary(IrOp::sext_b);
    case Op::sext_h:
        return unary(IrOp::sext_h);
    case Op::rev8:
        return unary(IrOp::rev8);
    case Op::clz:
        return unary(IrOp::clz);
    case Op::ctz:
        return unary(IrOp::ctz);
    case Op::cpop:
        return unary(IrOp::cpop);
    case Op::clzw:
        return unary(IrOp::clzw);
    case Op::ctzw:
        return unary(IrOp::ctzw);
    case Op::cpopw:
        return unary(IrOp::cpopw);
    default:
        return Lowering{};
    }
}

/// The size in bytes and the signedness of a load or store of the integer
/// registers, or size 0 if `op` is not one.
struct AccessKind {
    u8 size = 0;
    bool is_signed = false;
    bool is_store = false;
    bool is_fp = false;
};

constexpr AccessKind access_of(Op op) noexcept {
    switch (op) {
    case Op::lb:
        return {1, true, false, false};
    case Op::lh:
        return {2, true, false, false};
    case Op::lw:
        return {4, true, false, false};
    case Op::ld:
        return {8, false, false, false};
    case Op::lbu:
        return {1, false, false, false};
    case Op::lhu:
        return {2, false, false, false};
    case Op::lwu:
        return {4, false, false, false};
    case Op::sb:
        return {1, false, true, false};
    case Op::sh:
        return {2, false, true, false};
    case Op::sw:
        return {4, false, true, false};
    case Op::sd:
        return {8, false, true, false};
    case Op::flw:
        return {4, false, false, true};
    case Op::fld:
        return {8, false, false, true};
    case Op::fsw:
        return {4, false, true, true};
    case Op::fsd:
        return {8, false, true, true};
    default:
        return {};
    }
}

/// The arithmetic the backend may do itself, in the host's own floating
/// point, as the interpreter does (IMP-JIT-013).
struct FpKind {
    FpOp op = FpOp::add;
    u8 size = 0;
};

constexpr FpKind fp_of(Op op) noexcept {
    switch (op) {
    case Op::fadd_s:
        return {FpOp::add, 4};
    case Op::fsub_s:
        return {FpOp::sub, 4};
    case Op::fmul_s:
        return {FpOp::mul, 4};
    case Op::fdiv_s:
        return {FpOp::div, 4};
    case Op::fadd_d:
        return {FpOp::add, 8};
    case Op::fsub_d:
        return {FpOp::sub, 8};
    case Op::fmul_d:
        return {FpOp::mul, 8};
    case Op::fdiv_d:
        return {FpOp::div, 8};
    default:
        return {};
    }
}

/// Whether `op` is a floating-point computation: not a load or a store.
constexpr bool is_fp_computation(Op op) noexcept {
    switch (op) {
#define MYM_FP_CASE(name, format, mask, match) case Op::name:
        MYM_FP_OPS(MYM_FP_CASE)
#undef MYM_FP_CASE
        return true;
    default:
        return false;
    }
}

constexpr bool has_rounding_mode(Op op) noexcept {
    const Format format = info(op).format;
    return format == Format::r_rounded || format == Format::unary_rounded ||
           format == Format::r4_rounded;
}

/// Whether a floating-point computation reads an integer register.
constexpr bool fp_reads_integer(Op op) noexcept {
    return op == Op::fcvt_s_w || op == Op::fcvt_d_w || op == Op::fcvt_s_wu || op == Op::fcvt_d_wu ||
           op == Op::fcvt_s_l || op == Op::fcvt_d_l || op == Op::fcvt_s_lu || op == Op::fcvt_d_lu ||
           op == Op::fmv_w_x || op == Op::fmv_d_x || op == Op::fmv_h_x;
}

/// Whether a floating-point computation writes an integer register.
constexpr bool fp_writes_integer(Op op) noexcept {
    switch (op) {
    case Op::fle_s:
    case Op::fle_d:
    case Op::flt_s:
    case Op::flt_d:
    case Op::feq_s:
    case Op::feq_d:
    case Op::fleq_s:
    case Op::fleq_d:
    case Op::fltq_s:
    case Op::fltq_d:
    case Op::fcvt_w_s:
    case Op::fcvt_w_d:
    case Op::fcvt_wu_s:
    case Op::fcvt_wu_d:
    case Op::fcvt_l_s:
    case Op::fcvt_l_d:
    case Op::fcvt_lu_s:
    case Op::fcvt_lu_d:
    case Op::fmv_x_w:
    case Op::fmv_x_d:
    case Op::fmv_x_h:
    case Op::fclass_s:
    case Op::fclass_d:
    case Op::fcvtmod_w_d:
        return true;
    default:
        return false;
    }
}

constexpr bool is_branch(Op op) noexcept {
    return op == Op::beq || op == Op::bne || op == Op::blt || op == Op::bge || op == Op::bltu ||
           op == Op::bgeu;
}

constexpr Cond cond_of(Op op) noexcept {
    switch (op) {
    case Op::beq:
        return Cond::eq;
    case Op::bne:
        return Cond::ne;
    case Op::blt:
        return Cond::lt;
    case Op::bge:
        return Cond::ge;
    case Op::bltu:
        return Cond::ltu;
    default:
        return Cond::geu;
    }
}

/// Whether the interpreter is certain to leave the instruction by a trap or
/// a jump, so that nothing follows it in a region.
constexpr bool never_falls_through(Op op) noexcept {
    return op == Op::illegal || op == Op::count || op == Op::ecall || op == Op::ebreak ||
           op == Op::mret || op == Op::sret;
}

/// Whether the instruction does nothing but retire.
constexpr bool does_nothing(Op op) noexcept {
    return op == Op::fence || op == Op::fence_i;
}

class Builder {
public:
    Builder(const u8* page_bytes, u64 page, u32 context, const Features& features)
        : bytes_(page_bytes), page_(page), context_(context), features_(features) {}

    bool build(u32 entry, Region& region) {
        if (entry > last_fetch_offset || (entry & 1) != 0) {
            return false;
        }
        scan(entry);
        if (!present_.test(entry / 2)) {
            return false;
        }
        region = Region{};
        region.page = page_;
        region.context = context_;
        region.instructions = count_;
        emit(region);
        for (std::size_t index = 0; index < region.blocks.size(); ++index) {
            if (region.blocks[index].start == entry) {
                region.entry = static_cast<u32>(index);
            }
        }
        return true;
    }

private:
    bool fp_enabled() const noexcept { return (context_ & context::fp_enabled) != 0; }

    /// Whether the backend can do `op` without the interpreter.
    bool supported(IrOp op) const noexcept {
        switch (op) {
        case IrOp::clz:
        case IrOp::clzw:
            return features_.count_leading_zeros;
        case IrOp::ctz:
        case IrOp::ctzw:
            return features_.count_trailing_zeros;
        case IrOp::cpop:
        case IrOp::cpopw:
            return features_.count_ones;
        default:
            return true;
        }
    }

    /// Whether the instruction is lowered to operations of the IR, and not
    /// left to the interpreter.
    bool lowered(Op op, u32 word) const noexcept {
        if (const Lowering lowering = lowering_of(op); lowering.found) {
            return supported(lowering.op);
        }
        if (const AccessKind access = access_of(op); access.size != 0) {
            return !access.is_fp || (features_.floating_point && fp_enabled());
        }
        if (is_fp_computation(op)) {
            // Where it cannot trap: floating point is on, and the rounding
            // mode, if it has one, is one. Otherwise the interpreter takes
            // the trap.
            const bool rounds = !has_rounding_mode(op) || funct3_of(word) != 7 ||
                                (context_ & context::frm_valid) != 0;
            return features_.floating_point && fp_enabled() && rounds;
        }
        return op == Op::lui || op == Op::auipc || op == Op::mop_r || op == Op::mop_rr ||
               does_nothing(op);
    }

    Flow flow_of(Op op, u32 word) const noexcept {
        if (is_branch(op)) {
            return Flow::branch;
        }
        if (op == Op::jal) {
            return Flow::jump;
        }
        if (op == Op::jalr || never_falls_through(op)) {
            return Flow::away;
        }
        return lowered(op, word) ? Flow::straight : Flow::interpreted;
    }

    bool in_page(u64 address) const noexcept { return (address & ~u64{page_size - 1}) == page_; }

    /// Makes `address` the start of a block, if it is in the page, and
    /// queues it to be scanned.
    void lead_to(u64 address) {
        if (!in_page(address)) {
            return;
        }
        const u32 offset = static_cast<u32>(address - page_);
        if (offset > last_fetch_offset) {
            return;
        }
        leader_.set(offset / 2);
        if (!present_.test(offset / 2)) {
            work_.push_back(offset);
        }
    }

    Scanned decode_at(u32 offset) const noexcept {
        Scanned scanned;
        const u16 low = load_le<u16>(bytes_ + offset);
        if ((low & 3) != 3) {
            scanned.word = compressed_table()[low];
            scanned.length = 2;
        } else {
            scanned.word = load_le<u32>(bytes_ + offset);
            scanned.length = 4;
        }
        scanned.op = classify(scanned.word);
        scanned.flow = flow_of(scanned.op, scanned.word);
        return scanned;
    }

    /// Finds the instructions reachable from `entry` and where blocks start.
    void scan(u32 entry) {
        leader_.set(entry / 2);
        work_.push_back(entry);
        while (!work_.empty() && count_ < max_region_instructions) {
            u32 offset = work_.back();
            work_.pop_back();
            while (offset <= last_fetch_offset && count_ < max_region_instructions) {
                if (present_.test(offset / 2)) {
                    leader_.set(offset / 2); // two paths meet here
                    break;
                }
                const Scanned scanned = decode_at(offset);
                scanned_[offset / 2] = scanned;
                present_.set(offset / 2);
                lowest_ = std::min(lowest_, offset);
                highest_ = std::max(highest_, offset);
                ++count_;
                const u64 at = page_ + offset;
                const u64 after = at + scanned.length;
                if (scanned.flow == Flow::branch) {
                    lead_to(at + imm_b(scanned.word));
                    lead_to(after);
                    break;
                }
                if (scanned.flow == Flow::jump) {
                    lead_to(at + imm_j(scanned.word));
                    break;
                }
                if (scanned.flow == Flow::away) {
                    break;
                }
                if (scanned.flow == Flow::interpreted) {
                    lead_to(after);
                    break;
                }
                offset += scanned.length;
            }
        }
    }

    Target target(u64 address) const noexcept {
        Target result;
        result.pc = address;
        result.exists = true;
        if (in_page(address)) {
            const u32 offset = static_cast<u32>(address - page_);
            if ((offset & 1) == 0 && starts_block(offset)) {
                result.block = block_of_[offset / 2];
            }
        }
        return result;
    }

    Insn lower(const Scanned& scanned, u32 offset) const noexcept {
        const Decoded decoded = decode(scanned.word);
        const u64 at = page_ + offset;
        const u64 after = at + scanned.length;
        Insn insn;
        insn.at = static_cast<u16>(offset);
        insn.length = scanned.length;
        const Op op = scanned.op;

        if (scanned.flow == Flow::branch) {
            insn.op = IrOp::branch;
            insn.cond = cond_of(op);
            insn.a = decoded.rs1;
            insn.b = decoded.rs2;
            insn.taken = target(at + static_cast<u64>(decoded.imm));
            insn.next = target(after);
            return insn;
        }
        if (scanned.flow == Flow::jump) {
            insn.op = IrOp::jump;
            insn.dst = decoded.rd;
            insn.imm = static_cast<i64>(after);
            insn.next = target(at + static_cast<u64>(decoded.imm));
            return insn;
        }
        if (op == Op::jalr) {
            // Zicfilp: where landing pads are enforced, an indirect jump
            // that is neither a return nor software-guarded expects one, and
            // the interpreter sees to that.
            const bool expects_pad =
                (context_ & context::landing_pads) != 0 && !in_set(decoded.rs1);
            if (!expects_pad) {
                insn.op = IrOp::jump_indirect;
                insn.dst = decoded.rd;
                insn.a = decoded.rs1;
                insn.disp = decoded.imm;
                insn.imm = static_cast<i64>(after);
                return insn;
            }
        }
        if (scanned.flow == Flow::away) {
            insn.op = IrOp::interpret;
            return insn;
        }
        if (scanned.flow == Flow::interpreted) {
            insn.op = IrOp::interpret;
            insn.next = target(after);
            return insn;
        }

        if (const Lowering lowering = lowering_of(op); lowering.found) {
            insn.op = lowering.op;
            insn.dst = decoded.rd;
            insn.a = decoded.rs1;
            if (lowering.immediate) {
                insn.b_is_imm = true;
                insn.imm = decoded.imm;
            } else if (!lowering.unary) {
                insn.b = decoded.rs2;
            }
            if (insn.dst == 0) {
                insn = Insn{};
                insn.at = static_cast<u16>(offset);
                insn.length = scanned.length;
            }
            return insn;
        }
        if (const AccessKind access = access_of(op); access.size != 0) {
            insn.op = access.is_store ? (access.is_fp ? IrOp::store_fp : IrOp::store)
                                      : (access.is_fp ? IrOp::load_fp : IrOp::load);
            insn.size = access.size;
            insn.is_signed = access.is_signed;
            insn.a = decoded.rs1;
            insn.disp = decoded.imm;
            if (access.is_store) {
                insn.b = decoded.rs2;
            } else {
                insn.dst = decoded.rd;
            }
            return insn;
        }
        // Arithmetic in the dynamic rounding mode, which the host is already
        // in, is the backend's to do; the interpreter's own function does
        // the rest of floating point.
        if (const FpKind kind = fp_of(op); kind.size != 0 && funct3_of(scanned.word) == 7) {
            insn.op = IrOp::fp_binary;
            insn.fp = kind.op;
            insn.size = kind.size;
            insn.dst = decoded.rd;
            insn.a = decoded.rs1;
            insn.b = decoded.rs2;
            return insn;
        }
        if (is_fp_computation(op)) {
            insn.op = IrOp::fp_call;
            insn.imm = static_cast<i64>(u64{scanned.word} | (static_cast<u64>(op) << 32));
            insn.a = fp_reads_integer(op) ? decoded.rs1 : u8{0};
            insn.dst = fp_writes_integer(op) ? decoded.rd : u8{0};
            return insn;
        }
        if (decoded.rd != 0 && (op == Op::lui || op == Op::auipc)) {
            insn.op = IrOp::set;
            insn.dst = decoded.rd;
            insn.imm = op == Op::lui ? decoded.imm : static_cast<i64>(at) + decoded.imm;
            return insn;
        }
        if (decoded.rd != 0 && (op == Op::mop_r || op == Op::mop_rr)) {
            insn.op = IrOp::set;
            insn.dst = decoded.rd;
            return insn;
        }
        return insn; // does nothing
    }

    /// Makes the blocks: each runs from where it starts to an instruction
    /// that ends it, or to where the next one starts.
    void emit(Region& region) {
        // Only where an instruction was found is there anything to look at.
        std::vector<u32> starts;
        for (u32 offset = lowest_; offset <= highest_; offset += 2) {
            if (starts_block(offset)) {
                block_of_[offset / 2] = static_cast<i32>(starts.size());
                starts.push_back(offset);
            }
        }
        region.blocks.reserve(starts.size());
        for (const u32 start : starts) {
            Block block;
            block.start = static_cast<u16>(start);
            u32 offset = start;
            for (;;) {
                const Scanned& scanned = scanned_[offset / 2];
                Insn insn = lower(scanned, offset);
                insn.index = block.count++;
                block.insns.push_back(insn);
                for (u32 granule = offset / 2; granule < (offset + scanned.length) / 2; ++granule) {
                    region.coverage[granule / 64] |= u64{1} << (granule % 64);
                }
                if (scanned.flow != Flow::straight) {
                    break;
                }
                offset += scanned.length;
                const bool goes_on = offset <= last_fetch_offset && present_.test(offset / 2) &&
                                     !leader_.test(offset / 2);
                if (!goes_on) {
                    // Not an instruction: only where the block goes next.
                    Insn link;
                    link.op = IrOp::jump;
                    link.at = static_cast<u16>(offset);
                    link.length = 0;
                    link.index = block.count;
                    link.next = target(page_ + offset);
                    block.insns.push_back(link);
                    break;
                }
            }
            region.blocks.push_back(std::move(block));
        }
        // A block is taken to be in a loop if a branch reaches back over it.
        for (std::size_t index = 0; index < region.blocks.size(); ++index) {
            const Insn& last = region.blocks[index].insns.back();
            for (const Target& to : {last.taken, last.next}) {
                if (to.exists && to.block >= 0 && static_cast<std::size_t>(to.block) <= index) {
                    for (auto inside = static_cast<std::size_t>(to.block); inside <= index;
                         ++inside) {
                        region.blocks[inside].in_loop = true;
                    }
                }
            }
        }
    }

    const u8* bytes_;
    u64 page_;
    u32 context_;
    Features features_;
    /// Whether a block starts at `offset`: something leads there, and an
    /// instruction was found there.
    bool starts_block(u32 offset) const noexcept {
        return leader_.test(offset / 2) && present_.test(offset / 2);
    }

    static Workspace& workspace() {
        thread_local Workspace space;
        return space;
    }

    std::array<Scanned, page_size / 2>& scanned_ = workspace().scanned;
    std::array<i32, page_size / 2>& block_of_ = workspace().block_of;
    /// Where an instruction was found, and where a block starts if one was.
    std::bitset<page_size / 2> present_;
    std::bitset<page_size / 2> leader_;
    std::vector<u32> work_;
    u32 count_ = 0;
    /// The lowest and highest offsets an instruction was found at.
    u32 lowest_ = page_size;
    u32 highest_ = 0;
};

} // namespace

bool build_region(const u8* page_bytes, u64 page, u32 entry, u32 context, const Features& features,
                  Region& region) {
    Builder builder(page_bytes, page, context, features);
    return builder.build(entry, region);
}

} // namespace mym::jit
