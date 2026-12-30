// The x86-64 backend (IMP-JIT-011). asmjit assembles; which host register
// holds what was decided on the IR, and is only carried out here (ADR-0007).
//
// Host registers while compiled code runs:
//
//   rbx            the hart's state, 128 bytes in, so that every integer
//                  register is a one-byte displacement away
//   r14            the hart's clock when the current block began
//   rax, rcx, rdx  scratch
//   the rest       guest registers, as the region's allocation says
//
// rsp is 16-byte aligned between instructions, with the shadow space
// Windows wants below it.
#include <cstddef>
#include <unordered_map>

#include <asmjit/core.h>
#include <asmjit/x86.h>

#include "core/jit/backend.hpp"

namespace mym::jit {

namespace {

namespace x86 = asmjit::x86;
using asmjit::Imm;
using asmjit::Label;
using asmjit::Operand;
using x86::CondCode;
using Id = x86::Inst::Id;

constexpr i32 bias = 128;

/// The displacement from rbx of the byte `offset` bytes into the state.
constexpr i32 at(std::size_t offset) noexcept {
    return static_cast<i32>(offset) - bias;
}

const x86::Gp& state = x86::rbx;
const x86::Gp& clock = x86::r14;

#if defined(_WIN32)
// Callee-saved first: rsi and rdi are, in the Windows convention.
const x86::Gp allocatable[] = {x86::rbp, x86::rsi, x86::rdi, x86::r12, x86::r13,
                               x86::r15, x86::r8,  x86::r9,  x86::r10, x86::r11};
const x86::Gp saved[] = {x86::rbp, x86::rbx, x86::rsi, x86::rdi,
                         x86::r12, x86::r13, x86::r14, x86::r15};
const x86::Gp& argument0 = x86::rcx;
const x86::Gp& argument1 = x86::rdx;
const x86::Gp& argument2 = x86::r8;
/// How many of `allocatable`, from the first, a call leaves as they were.
constexpr std::size_t preserved_by_calls = 6;
/// What keeps rsp aligned inside a call, with the shadow space.
constexpr i32 frame = 40;
#else
const x86::Gp allocatable[] = {x86::rbp, x86::r12, x86::r13, x86::r15, x86::r8,
                               x86::r9,  x86::r10, x86::r11, x86::rsi, x86::rdi};
const x86::Gp saved[] = {x86::rbp, x86::rbx, x86::r12, x86::r13, x86::r14, x86::r15};
const x86::Gp& argument0 = x86::rdi;
const x86::Gp& argument1 = x86::rsi;
const x86::Gp& argument2 = x86::rdx;
constexpr std::size_t preserved_by_calls = 4;
constexpr i32 frame = 8;
#endif

constexpr bool fits_i32(i64 value) noexcept {
    return value >= INT32_MIN && value <= INT32_MAX;
}

constexpr u64 box_single = 0xffff'ffff'0000'0000u;
constexpr u64 canonical_nan_single = 0xffff'ffff'7fc0'0000u;
constexpr u64 canonical_nan_double = 0x7ff8'0000'0000'0000u;

/// Records that the assembler refused something.
class Failure final : public asmjit::ErrorHandler {
public:
    void handle_error(asmjit::Error /*error*/, const char* /*message*/,
                      asmjit::BaseEmitter* /*origin*/) override {
        failed = true;
    }
    bool failed = false;
};

/// Copies assembled code out of its holder.
bool take(asmjit::CodeHolder& code, const Failure& failure, std::vector<u8>& out) {
    if (failure.failed || code.flatten() != asmjit::Error::kOk) {
        return false;
    }
    out.resize(code.code_size());
    return code.copy_flattened_data(out.data(), out.size()) == asmjit::Error::kOk;
}

class Emitter {
public:
    Emitter(const Region& region, u64 entry_pc, u64 page_addend, const Runtime& runtime,
            Compiled& compiled)
        : region_(region), entry_pc_(entry_pc), page_addend_(page_addend), runtime_(runtime),
          compiled_(compiled) {
        code_.init(asmjit::Environment::host());
        code_.set_error_handler(&failure_);
        code_.attach(&a);
    }

    bool run() {
        trampoline_ = a.new_label();
        fp_trampoline_ = a.new_label();
        refused_ = a.new_label();
        budget_ = a.new_label();
        blocks_.reserve(region_.blocks.size());
        for (std::size_t index = 0; index < region_.blocks.size(); ++index) {
            blocks_.push_back(a.new_label());
        }

        entry();
        for (std::size_t index = 0; index < region_.blocks.size(); ++index) {
            block(index);
        }
        for (const Slow& slow : slow_) {
            a.bind(slow.from);
            a.mov(x86::edx, Imm(slow.info));
            a.call(trampoline_);
            a.jmp(slow.back);
        }
        for (const Fix& fix : fixes_) {
            a.bind(fix.from);
            a.mov(x86::rax, Imm(fix.value));
            a.mov(fix.to, x86::rax);
            a.jmp(fix.back);
        }
        for (std::size_t index = 0; index < region_.blocks.size(); ++index) {
            a.bind(short_of_budget_[index]);
            a.mov(x86::eax, Imm(region_.blocks[index].start));
            a.jmp(budget_);
        }
        if (!exits()) {
            return false;
        }
        shared();

        if (!take(code_, failure_, compiled_.code)) {
            return false;
        }
        for (std::size_t index = 0; index < exits_.size(); ++index) {
            compiled_.links[index].unresolved =
                static_cast<u32>(code_.label_offset(exits_[index].unresolved));
        }
        return true;
    }

private:
    /// A memory access that missed the TLB, or anything else that the
    /// interpreter finishes: where it left the fast path, where it rejoins,
    /// and which instruction it is.
    struct Slow {
        Label from;
        Label back;
        u32 info;
    };
    /// A value stored out of line: a result that turned out to be a NaN.
    struct Fix {
        Label from;
        Label back;
        x86::Mem to;
        u64 value;
    };
    /// A way out of the region to a known address.
    struct Exit {
        u64 pc;
        Label label;
        Label unresolved;
    };

    // --- Guest registers ------------------------------------------------------

    bool held(u8 reg) const noexcept { return reg != 0 && region_.host[reg] >= 0; }
    x86::Gp host(u8 reg) const noexcept { return allocatable[static_cast<u8>(region_.host[reg])]; }
    static x86::Mem home(u8 reg, u32 size = 8) noexcept {
        return x86::ptr(state, at(offsetof(HartState, x) + 8 * std::size_t{reg}), size);
    }
    static x86::Mem fp_home(u8 reg, u32 size = 8) noexcept {
        return x86::ptr(state, at(offsetof(HartState, f) + 8 * std::size_t{reg}), size);
    }
    static x86::Mem field(std::size_t offset, u32 size = 8) noexcept {
        return x86::ptr(state, at(offset), size);
    }

    void set(const x86::Gp& to, i64 value) {
        if (value == 0) {
            a.xor_(to.r32(), to.r32());
        } else {
            a.mov(to, Imm(value));
        }
    }
    void load(const x86::Gp& to, u8 reg) {
        if (reg == 0) {
            a.xor_(to.r32(), to.r32());
        } else if (!held(reg)) {
            a.mov(to, home(reg));
        } else if (host(reg).id() != to.id()) {
            a.mov(to, host(reg));
        }
    }
    /// The low half, zero-extended.
    void load32(const x86::Gp& to, u8 reg) {
        if (reg == 0) {
            a.xor_(to.r32(), to.r32());
        } else if (!held(reg)) {
            a.mov(to.r32(), home(reg, 4));
        } else {
            a.mov(to.r32(), host(reg).r32());
        }
    }
    void store(u8 reg, const x86::Gp& from) {
        if (reg == 0) {
            return;
        }
        if (!held(reg)) {
            a.mov(home(reg), from);
        } else if (host(reg).id() != from.id()) {
            a.mov(host(reg), from);
        }
    }
    void store_constant(u8 reg, i64 value) {
        if (reg == 0) {
            return;
        }
        if (held(reg)) {
            set(host(reg), value);
        } else if (fits_i32(value)) {
            a.mov(home(reg), Imm(value));
        } else {
            a.mov(x86::rdx, Imm(value));
            a.mov(home(reg), x86::rdx);
        }
    }
    /// The second operand in a register.
    void load_b(const x86::Gp& to, const Insn& insn) {
        if (insn.b_is_imm) {
            set(to, insn.imm);
        } else {
            load(to, insn.b);
        }
    }
    /// The second operand as an instruction can take it: a host register, the
    /// register's place in the hart, or an immediate. A constant that is no
    /// immediate goes in rdx.
    Operand rhs(const Insn& insn, u32 size = 8, bool immediate_allowed = true) {
        if (insn.b_is_imm || insn.b == 0) {
            const i64 value = insn.b_is_imm ? insn.imm : 0;
            if (size == 4 && immediate_allowed) {
                return Imm(static_cast<i32>(static_cast<u32>(value)));
            }
            if (fits_i32(value) && immediate_allowed) {
                return Imm(value);
            }
            set(x86::rdx, value);
            return size == 4 ? x86::edx : x86::rdx;
        }
        if (held(insn.b)) {
            return size == 4 ? host(insn.b).r32() : host(insn.b);
        }
        return home(insn.b, size);
    }
    /// A register as an operand that is a register or memory.
    Operand source(u8 reg, u32 size, const x86::Gp& scratch) {
        if (reg == 0) {
            a.xor_(scratch.r32(), scratch.r32());
            return size == 4 ? scratch.r32() : scratch;
        }
        if (held(reg)) {
            return size == 4 ? host(reg).r32() : host(reg);
        }
        return home(reg, size);
    }
    /// Where a result is computed: in the destination's own register, unless
    /// putting the first operand there would overwrite the second.
    x86::Gp work(const Insn& insn) const noexcept {
        if (!held(insn.dst) || (!insn.b_is_imm && insn.b == insn.dst && insn.a != insn.dst)) {
            return x86::rax;
        }
        return host(insn.dst);
    }
    x86::Gp work_unary(const Insn& insn) const noexcept {
        return held(insn.dst) ? host(insn.dst) : x86::rax;
    }

    void write_back() {
        for (u8 reg = 1; reg < 32; ++reg) {
            if (((region_.dirty >> reg) & 1) != 0) {
                a.mov(home(reg), host(reg));
            }
        }
    }
    void reload() {
        for (u8 reg = 1; reg < 32; ++reg) {
            if (((region_.allocated >> reg) & 1) != 0) {
                a.mov(host(reg), home(reg));
            }
        }
    }

    // --- Integer operations ---------------------------------------------------

    static bool commutes(Id id) noexcept {
        return id == x86::Inst::kIdAdd || id == x86::Inst::kIdAnd || id == x86::Inst::kIdOr ||
               id == x86::Inst::kIdXor || id == x86::Inst::kIdImul;
    }

    void alu(Insn insn, Id id) {
        if (commutes(id) && !insn.b_is_imm && insn.b == insn.dst && insn.a != insn.dst) {
            std::swap(insn.a, insn.b);
        }
        const bool multiplies = id == x86::Inst::kIdImul;
        // In place in the hart, if that is where the destination is and it
        // is its own first operand.
        const bool in_place = !held(insn.dst) && insn.a == insn.dst && !multiplies &&
                              (insn.b_is_imm || insn.b == 0 || held(insn.b));
        if (in_place) {
            const Operand right = rhs(insn);
            a.emit(id, home(insn.dst), right);
            return;
        }
        const x86::Gp to = work(insn);
        const Operand right = rhs(insn, 8, !multiplies);
        load(to, insn.a);
        a.emit(id, to, right);
        store(insn.dst, to);
    }

    void alu_word(Insn insn, Id id) {
        if (commutes(id) && !insn.b_is_imm && insn.b == insn.dst && insn.a != insn.dst) {
            std::swap(insn.a, insn.b);
        }
        const x86::Gp to = work(insn);
        const Operand right = rhs(insn, 4, id != x86::Inst::kIdImul);
        load32(to, insn.a);
        a.emit(id, to.r32(), right);
        a.movsxd(to, to.r32());
        store(insn.dst, to);
    }

    /// Shifts and rotates. The host masks the count as RISC-V does.
    void shift(const Insn& insn, Id id, bool word) {
        const x86::Gp to = work_unary(insn);
        if (!insn.b_is_imm) {
            load(x86::rcx, insn.b); // first: the destination may be the count
        }
        if (word) {
            load32(to, insn.a);
        } else {
            load(to, insn.a);
        }
        const x86::Gp sized = word ? to.r32() : to;
        if (insn.b_is_imm) {
            a.emit(id, sized, Imm(insn.imm & (word ? 31 : 63)));
        } else {
            a.emit(id, sized, x86::cl);
        }
        if (word) {
            a.movsxd(to, to.r32());
        }
        store(insn.dst, to);
    }

    void compare_into(const Insn& insn, CondCode condition) {
        const Operand right = rhs(insn);
        x86::Gp left = x86::rax;
        if (held(insn.a)) {
            left = host(insn.a);
        } else {
            load(x86::rax, insn.a);
        }
        a.emit(x86::Inst::kIdCmp, left, right);
        a.set(condition, x86::al);
        a.movzx(x86::eax, x86::al);
        store(insn.dst, x86::rax);
    }

    void multiply_high(const Insn& insn) {
        load_b(x86::rcx, insn);
        load(x86::rax, insn.a);
        if (insn.op == IrOp::mulh) {
            a.imul(x86::rdx, x86::rax, x86::rcx);
        } else {
            a.mul(x86::rdx, x86::rax, x86::rcx);
        }
        if (insn.op == IrOp::mulhsu) {
            // The unsigned product is too large by b if a is negative.
            load(x86::rax, insn.a);
            a.sar(x86::rax, 63);
            a.and_(x86::rax, x86::rcx);
            a.sub(x86::rdx, x86::rax);
        }
        store(insn.dst, x86::rdx);
    }

    /// Division, which never traps in RISC-V: dividing by zero and the one
    /// overflow have defined results, which the host's instruction must not
    /// be given.
    void divide(const Insn& insn, bool is_signed, bool remainder, bool word) {
        const x86::Gp divisor = word ? x86::ecx : x86::rcx;
        const x86::Gp low = word ? x86::eax : x86::rax;
        const x86::Gp high = word ? x86::edx : x86::rdx;
        load_b(x86::rcx, insn);
        load(x86::rax, insn.a);
        const Label by_zero = a.new_label();
        const Label by_minus_one = a.new_label();
        const Label done = a.new_label();
        a.test(divisor, divisor);
        a.jz(by_zero);
        if (is_signed) {
            a.cmp(divisor, Imm(-1));
            a.je(by_minus_one);
            if (word) {
                a.cdq(x86::edx, x86::eax);
            } else {
                a.cqo(x86::rdx, x86::rax);
            }
            a.idiv(high, low, divisor);
        } else {
            a.xor_(x86::edx, x86::edx);
            a.div(high, low, divisor);
        }
        if (remainder) {
            a.mov(low, high);
        }
        a.jmp(done);
        a.bind(by_zero);
        if (!remainder) {
            a.mov(x86::rax, Imm(-1));
        }
        if (is_signed) {
            a.jmp(done);
            a.bind(by_minus_one);
            if (remainder) {
                a.xor_(x86::eax, x86::eax);
            } else {
                a.neg(low);
            }
        }
        a.bind(done);
        if (word) {
            a.movsxd(x86::rax, x86::eax);
        }
        store(insn.dst, x86::rax);
    }

    /// (a << shift) + b, with only the low half of a if `narrow`.
    void shift_add(const Insn& insn, u32 by, bool narrow) {
        x86::Gp index = x86::rax;
        if (narrow) {
            load32(x86::rax, insn.a);
        } else if (held(insn.a)) {
            index = host(insn.a);
        } else {
            load(x86::rax, insn.a);
        }
        x86::Gp base = x86::rcx;
        if (!insn.b_is_imm && held(insn.b)) {
            base = host(insn.b);
        } else {
            load_b(x86::rcx, insn);
        }
        const x86::Gp to = work_unary(insn);
        a.lea(to, x86::ptr(base, index, by));
        store(insn.dst, to);
    }

    /// and, or and exclusive-or with the complement.
    void with_complement(const Insn& insn) {
        if (insn.op == IrOp::xnor) {
            const Operand right = rhs(insn);
            load(x86::rax, insn.a);
            a.emit(x86::Inst::kIdXor, x86::rax, right);
            a.not_(x86::rax);
        } else {
            load_b(x86::rax, insn);
            a.not_(x86::rax);
            const Operand left = source(insn.a, 8, x86::rcx);
            a.emit(insn.op == IrOp::andn ? x86::Inst::kIdAnd : x86::Inst::kIdOr, x86::rax, left);
        }
        store(insn.dst, x86::rax);
    }

    void minimum_or_maximum(const Insn& insn, CondCode replace_if) {
        const Operand right = rhs(insn, 8, false);
        load(x86::rax, insn.a);
        a.emit(x86::Inst::kIdCmp, x86::rax, right);
        a.emit(x86::Inst::cmovcc_from_cond(replace_if), x86::rax, right);
        store(insn.dst, x86::rax);
    }

    void single_bit(const Insn& insn, Id id) {
        const x86::Gp to = work_unary(insn);
        if (!insn.b_is_imm) {
            load(x86::rcx, insn.b);
        }
        load(to, insn.a);
        if (insn.b_is_imm) {
            a.emit(id, to, Imm(insn.imm & 63));
        } else {
            a.emit(id, to, x86::rcx);
        }
        store(insn.dst, to);
    }

    void extract_bit(const Insn& insn) {
        if (!insn.b_is_imm) {
            load(x86::rcx, insn.b);
        }
        load(x86::rax, insn.a);
        if (insn.b_is_imm) {
            a.shr(x86::rax, Imm(insn.imm & 63));
        } else {
            a.shr(x86::rax, x86::cl);
        }
        a.and_(x86::eax, 1);
        store(insn.dst, x86::rax);
    }

    /// Zicond: zero if b is, or is not, zero, and a otherwise.
    void conditional_zero(const Insn& insn, bool if_zero) {
        if (insn.b_is_imm || insn.b == 0) {
            const bool is_zero = !insn.b_is_imm || insn.imm == 0;
            if (is_zero == if_zero) {
                store_constant(insn.dst, 0);
            } else {
                const x86::Gp to = work_unary(insn);
                load(to, insn.a);
                store(insn.dst, to);
            }
            return;
        }
        load(x86::rax, insn.a);
        a.xor_(x86::ecx, x86::ecx);
        if (held(insn.b)) {
            a.test(host(insn.b), host(insn.b));
        } else {
            a.cmp(home(insn.b), Imm(0));
        }
        a.cmov(if_zero ? CondCode::kE : CondCode::kNE, x86::rax, x86::rcx);
        store(insn.dst, x86::rax);
    }

    void unary(const Insn& insn) {
        const x86::Gp to = work_unary(insn);
        switch (insn.op) {
        case IrOp::sext_b:
        case IrOp::sext_h: {
            const u32 size = insn.op == IrOp::sext_b ? 1 : 2;
            if (insn.a == 0) {
                set(to, 0);
            } else if (held(insn.a)) {
                a.movsx(to, size == 1 ? host(insn.a).r8() : host(insn.a).r16());
            } else {
                a.movsx(to, home(insn.a, size));
            }
            break;
        }
        case IrOp::rev8:
            load(to, insn.a);
            a.bswap(to);
            break;
        case IrOp::clz:
            a.emit(x86::Inst::kIdLzcnt, to, source(insn.a, 8, x86::rcx));
            break;
        case IrOp::ctz:
            a.emit(x86::Inst::kIdTzcnt, to, source(insn.a, 8, x86::rcx));
            break;
        case IrOp::cpop:
            a.emit(x86::Inst::kIdPopcnt, to, source(insn.a, 8, x86::rcx));
            break;
        case IrOp::clzw:
            a.emit(x86::Inst::kIdLzcnt, to.r32(), source(insn.a, 4, x86::rcx));
            break;
        case IrOp::ctzw:
            a.emit(x86::Inst::kIdTzcnt, to.r32(), source(insn.a, 4, x86::rcx));
            break;
        default:
            a.emit(x86::Inst::kIdPopcnt, to.r32(), source(insn.a, 4, x86::rcx));
            break;
        }
        store(insn.dst, to);
    }

    // --- Memory ---------------------------------------------------------------

    static u32 info_of(const Insn& insn) noexcept { return insn.at | (u32{insn.index} << 16); }

    /// Hands the instruction to the interpreter from `from`, and goes on at
    /// `back`.
    void interpret_from(const Label& from, const Label& back, const Insn& insn) {
        slow_.push_back(Slow{from, back, info_of(insn)});
    }

    /// Looks the address a + disp up in the data TLB (IMP-MEM-001), as the
    /// interpreter's fast path does. Leaves it in rax and what makes it a
    /// host address in rcx, or goes to `miss` if the page may not be
    /// accessed this way without the slow path, or the access crosses into
    /// another page.
    void translate(const Insn& insn, bool write, const Label& miss) {
        const i32 displacement = static_cast<i32>(insn.disp);
        if (insn.a == 0) {
            set(x86::rax, displacement);
        } else if (held(insn.a)) {
            a.lea(x86::rax, x86::ptr(host(insn.a), displacement));
        } else {
            a.mov(x86::rax, home(insn.a));
            if (displacement != 0) {
                a.add(x86::rax, Imm(displacement));
            }
        }
        const unsigned tlb = (region_.context >> context::data_tlb_shift) & context::data_tlb_mask;
        const std::size_t table =
            offsetof(HartState, tlb) + tlb * sizeof(HartState::TlbEntry) * HartState::tlb_entries;
        const std::size_t tag = write ? offsetof(HartState::TlbEntry, write_tag)
                                      : offsetof(HartState::TlbEntry, read_tag);
        // The index, already times the size of an entry, and the page of
        // the access's last byte, which is not the page the entry holds if
        // the access runs into the next one.
        a.mov(x86::rcx, x86::rax);
        a.shr(x86::rcx, platform::page_shift - 5);
        a.and_(x86::ecx, Imm((HartState::tlb_entries - 1) << 5));
        a.lea(x86::rdx, x86::ptr(x86::rax, insn.size - 1));
        a.and_(x86::rdx, Imm(-static_cast<i32>(platform::page_size)));
        a.cmp(x86::rdx, x86::ptr(state, x86::rcx, 0, at(table + tag), 8));
        a.jne(miss);
        a.mov(x86::rcx,
              x86::ptr(state, x86::rcx, 0, at(table + offsetof(HartState::TlbEntry, addend)), 8));
    }

    void load_memory(const Insn& insn) {
        const Label miss = a.new_label();
        const Label back = a.new_label();
        translate(insn, false, miss);
        const x86::Gp to = work_unary(insn);
        const x86::Mem from = x86::ptr(x86::rax, x86::rcx, 0, 0, insn.size);
        if (insn.size == 8) {
            a.mov(to, from);
        } else if (insn.size == 4 && insn.is_signed) {
            a.movsxd(to, from);
        } else if (insn.size == 4) {
            a.mov(to.r32(), from);
        } else if (insn.is_signed) {
            a.movsx(to, from);
        } else {
            a.movzx(to.r32(), from);
        }
        store(insn.dst, to);
        a.bind(back);
        interpret_from(miss, back, insn);
    }

    void store_memory(const Insn& insn) {
        const Label miss = a.new_label();
        const Label back = a.new_label();
        translate(insn, true, miss);
        const x86::Mem to = x86::ptr(x86::rax, x86::rcx, 0, 0, insn.size);
        if (insn.b == 0) {
            a.mov(to, Imm(0));
        } else {
            x86::Gp value = x86::rdx;
            if (held(insn.b)) {
                value = host(insn.b);
            } else {
                a.mov(x86::rdx, home(insn.b));
            }
            a.mov(to, insn.size == 8   ? value
                      : insn.size == 4 ? value.r32()
                      : insn.size == 2 ? value.r16()
                                       : value.r8());
        }
        a.bind(back);
        interpret_from(miss, back, insn);
    }

    // --- Floating point -------------------------------------------------------

    /// Marks the floating-point state dirty, as writing a register does.
    void dirty_fp() { a.or_(field(offsetof(HartState, mstatus)), Imm(mstatus::fs)); }

    void load_fp(const Insn& insn) {
        const Label miss = a.new_label();
        const Label back = a.new_label();
        translate(insn, false, miss);
        if (insn.size == 8) {
            a.mov(x86::rax, x86::ptr(x86::rax, x86::rcx, 0, 0, 8));
        } else {
            a.mov(x86::eax, x86::ptr(x86::rax, x86::rcx, 0, 0, 4));
            a.mov(x86::rdx, Imm(box_single));
            a.or_(x86::rax, x86::rdx);
        }
        a.mov(fp_home(insn.dst), x86::rax);
        dirty_fp();
        a.bind(back);
        interpret_from(miss, back, insn);
    }

    void store_fp(const Insn& insn) {
        const Label miss = a.new_label();
        const Label back = a.new_label();
        translate(insn, true, miss);
        if (insn.size == 8) {
            a.mov(x86::rdx, fp_home(insn.b));
            a.mov(x86::ptr(x86::rax, x86::rcx, 0, 0, 8), x86::rdx);
        } else {
            a.mov(x86::edx, fp_home(insn.b, 4));
            a.mov(x86::ptr(x86::rax, x86::rcx, 0, 0, 4), x86::edx);
        }
        a.bind(back);
        interpret_from(miss, back, insn);
    }

    /// Arithmetic in the host's floating point, in the rounding mode it is
    /// already in for the guest, its flags accruing in the host as the
    /// interpreter's do (ADR-0002). A NaN result becomes the canonical one.
    void fp_binary(const Insn& insn) {
        const Label back = a.new_label();
        const Label nan = a.new_label();
        static constexpr Id doubles[] = {x86::Inst::kIdAddsd, x86::Inst::kIdSubsd,
                                         x86::Inst::kIdMulsd, x86::Inst::kIdDivsd};
        static constexpr Id singles[] = {x86::Inst::kIdAddss, x86::Inst::kIdSubss,
                                         x86::Inst::kIdMulss, x86::Inst::kIdDivss};
        const auto which = static_cast<std::size_t>(insn.fp);
        if (insn.size == 8) {
            a.movsd(x86::xmm0, fp_home(insn.a));
            a.emit(doubles[which], x86::xmm0, fp_home(insn.b));
            a.ucomisd(x86::xmm0, x86::xmm0);
            a.jp(nan);
            a.movsd(fp_home(insn.dst), x86::xmm0);
            fixes_.push_back(Fix{nan, back, fp_home(insn.dst), canonical_nan_double});
        } else {
            // An operand that is not a boxed single is a NaN to the guest:
            // the interpreter deals with those.
            const Label unboxed = a.new_label();
            const Label rejoin = a.new_label();
            a.mov(x86::rax, fp_home(insn.a));
            a.mov(x86::rdx, fp_home(insn.b));
            a.mov(x86::rcx, x86::rax);
            a.and_(x86::rcx, x86::rdx);
            a.shr(x86::rcx, 32);
            a.cmp(x86::ecx, Imm(-1));
            a.jne(unboxed);
            a.movd(x86::xmm0, x86::eax);
            a.movd(x86::xmm1, x86::edx);
            a.emit(singles[which], x86::xmm0, x86::xmm1);
            a.ucomiss(x86::xmm0, x86::xmm0);
            a.jp(nan);
            a.movd(x86::eax, x86::xmm0);
            a.mov(x86::rdx, Imm(box_single));
            a.or_(x86::rax, x86::rdx);
            a.mov(fp_home(insn.dst), x86::rax);
            fixes_.push_back(Fix{nan, back, fp_home(insn.dst), canonical_nan_single});
            a.bind(back);
            dirty_fp();
            a.bind(rejoin);
            interpret_from(unboxed, rejoin, insn);
            return;
        }
        a.bind(back);
        dirty_fp();
    }

    // --- Control --------------------------------------------------------------

    /// Counts the block's instructions as retired (IMP-SEAM-004). It leaves
    /// the flags alone.
    void retire(const Block& block) { a.lea(clock, x86::ptr(clock, block.count)); }

    Label exit_to(u64 pc) {
        if (const auto found = exit_of_.find(pc); found != exit_of_.end()) {
            return exits_[found->second].label;
        }
        exit_of_.emplace(pc, exits_.size());
        exits_.push_back(Exit{pc, a.new_label(), a.new_label()});
        return exits_.back().label;
    }

    Label label_of(const Target& target) {
        return target.block >= 0 ? blocks_[static_cast<std::size_t>(target.block)]
                                 : exit_to(target.pc);
    }

    /// Goes to `target`, which is nothing to do if it is the block that
    /// comes next.
    void go(const Target& target, std::size_t index) {
        if (target.block < 0 || static_cast<std::size_t>(target.block) != index + 1) {
            a.jmp(label_of(target));
        }
    }

    void branch(const Insn& insn, std::size_t index) {
        static constexpr CondCode conditions[] = {CondCode::kE,  CondCode::kNE, CondCode::kL,
                                                  CondCode::kGE, CondCode::kB,  CondCode::kAE};
        const Operand right = rhs(insn);
        x86::Gp left = x86::rax;
        if (held(insn.a)) {
            left = host(insn.a);
        } else {
            load(x86::rax, insn.a);
        }
        if (right.is_imm() && right.as<Imm>().value() == 0) {
            a.test(left, left);
        } else {
            a.emit(x86::Inst::kIdCmp, left, right);
        }
        a.j(conditions[static_cast<std::size_t>(insn.cond)], label_of(insn.taken));
        go(insn.next, index);
    }

    /// An indirect jump finds its target's compiled code in the jump cache
    /// (IMP-JIT-004), and leaves compiled code if it is not there.
    void jump_indirect(const Insn& insn) {
        const i32 displacement = static_cast<i32>(insn.disp);
        if (insn.a == 0) {
            set(x86::rax, displacement);
        } else if (held(insn.a)) {
            a.lea(x86::rax, x86::ptr(host(insn.a), displacement));
        } else {
            a.mov(x86::rax, home(insn.a));
            if (displacement != 0) {
                a.add(x86::rax, Imm(displacement));
            }
        }
        a.and_(x86::rax, Imm(-2));
        store_constant(insn.dst, insn.imm);
        write_back();
        // The low bit of an address is clear, so this is twice the index,
        // and an entry is sixteen bytes.
        const i32 cache = at(offsetof(HartState, jump_cache));
        const Label miss = a.new_label();
        a.mov(x86::ecx, x86::eax);
        a.and_(x86::ecx, Imm((HartState::jump_cache_entries - 1) << 1));
        a.cmp(x86::rax, x86::ptr(state, x86::rcx, 3, cache, 8));
        a.jne(miss);
        a.jmp(x86::ptr(state, x86::rcx, 3, cache + 8, 8));
        a.bind(miss);
        a.mov(field(offsetof(HartState, pc)), x86::rax);
        a.mov(field(offsetof(HartState, jit_exit), 4), Imm(HartState::exit_plain));
        leave(runtime_.exit_storing_clock);
    }

    void leave(const u8* stub) {
        a.mov(x86::rax, Imm(reinterpret_cast<std::uintptr_t>(stub)));
        a.jmp(x86::rax);
    }

    void block(std::size_t index) {
        const Block& block = region_.blocks[index];
        // IMP-JIT-022: the block runs only if all of it fits in the budget.
        short_of_budget_.push_back(a.new_label());
        a.bind(blocks_[index]);
        a.lea(x86::rax, x86::ptr(clock, block.count));
        a.cmp(x86::rax, field(offsetof(HartState, stop_at)));
        a.ja(short_of_budget_[index]);

        for (const Insn& insn : block.insns) {
            switch (insn.op) {
            case IrOp::nop:
                break;
            case IrOp::set:
                store_constant(insn.dst, insn.imm);
                break;
            case IrOp::mov: {
                const x86::Gp to = work_unary(insn);
                load(to, insn.a);
                store(insn.dst, to);
                break;
            }
            case IrOp::add:
                alu(insn, x86::Inst::kIdAdd);
                break;
            case IrOp::sub:
                alu(insn, x86::Inst::kIdSub);
                break;
            case IrOp::and_:
                alu(insn, x86::Inst::kIdAnd);
                break;
            case IrOp::or_:
                alu(insn, x86::Inst::kIdOr);
                break;
            case IrOp::xor_:
                alu(insn, x86::Inst::kIdXor);
                break;
            case IrOp::mul:
                alu(insn, x86::Inst::kIdImul);
                break;
            case IrOp::addw:
                alu_word(insn, x86::Inst::kIdAdd);
                break;
            case IrOp::subw:
                alu_word(insn, x86::Inst::kIdSub);
                break;
            case IrOp::mulw:
                alu_word(insn, x86::Inst::kIdImul);
                break;
            case IrOp::shl:
                shift(insn, x86::Inst::kIdShl, false);
                break;
            case IrOp::shr:
                shift(insn, x86::Inst::kIdShr, false);
                break;
            case IrOp::sar:
                shift(insn, x86::Inst::kIdSar, false);
                break;
            case IrOp::rol:
                shift(insn, x86::Inst::kIdRol, false);
                break;
            case IrOp::ror:
                shift(insn, x86::Inst::kIdRor, false);
                break;
            case IrOp::shlw:
                shift(insn, x86::Inst::kIdShl, true);
                break;
            case IrOp::shrw:
                shift(insn, x86::Inst::kIdShr, true);
                break;
            case IrOp::sarw:
                shift(insn, x86::Inst::kIdSar, true);
                break;
            case IrOp::rolw:
                shift(insn, x86::Inst::kIdRol, true);
                break;
            case IrOp::rorw:
                shift(insn, x86::Inst::kIdRor, true);
                break;
            case IrOp::slt:
                compare_into(insn, CondCode::kL);
                break;
            case IrOp::sltu:
                compare_into(insn, CondCode::kB);
                break;
            case IrOp::mulh:
            case IrOp::mulhsu:
            case IrOp::mulhu:
                multiply_high(insn);
                break;
            case IrOp::div:
                divide(insn, true, false, false);
                break;
            case IrOp::divu:
                divide(insn, false, false, false);
                break;
            case IrOp::rem:
                divide(insn, true, true, false);
                break;
            case IrOp::remu:
                divide(insn, false, true, false);
                break;
            case IrOp::divw:
                divide(insn, true, false, true);
                break;
            case IrOp::divuw:
                divide(insn, false, false, true);
                break;
            case IrOp::remw:
                divide(insn, true, true, true);
                break;
            case IrOp::remuw:
                divide(insn, false, true, true);
                break;
            case IrOp::sh1add:
                shift_add(insn, 1, false);
                break;
            case IrOp::sh2add:
                shift_add(insn, 2, false);
                break;
            case IrOp::sh3add:
                shift_add(insn, 3, false);
                break;
            case IrOp::add_uw:
                shift_add(insn, 0, true);
                break;
            case IrOp::sh1add_uw:
                shift_add(insn, 1, true);
                break;
            case IrOp::sh2add_uw:
                shift_add(insn, 2, true);
                break;
            case IrOp::sh3add_uw:
                shift_add(insn, 3, true);
                break;
            case IrOp::shl_uw: {
                const x86::Gp to = work_unary(insn);
                load32(to, insn.a);
                a.shl(to, Imm(insn.imm & 63));
                store(insn.dst, to);
                break;
            }
            case IrOp::andn:
            case IrOp::orn:
            case IrOp::xnor:
                with_complement(insn);
                break;
            case IrOp::min:
                minimum_or_maximum(insn, CondCode::kG);
                break;
            case IrOp::minu:
                minimum_or_maximum(insn, CondCode::kA);
                break;
            case IrOp::max:
                minimum_or_maximum(insn, CondCode::kL);
                break;
            case IrOp::maxu:
                minimum_or_maximum(insn, CondCode::kB);
                break;
            case IrOp::bclr:
                single_bit(insn, x86::Inst::kIdBtr);
                break;
            case IrOp::binv:
                single_bit(insn, x86::Inst::kIdBtc);
                break;
            case IrOp::bset:
                single_bit(insn, x86::Inst::kIdBts);
                break;
            case IrOp::bext:
                extract_bit(insn);
                break;
            case IrOp::czero_eqz:
                conditional_zero(insn, true);
                break;
            case IrOp::czero_nez:
                conditional_zero(insn, false);
                break;
            case IrOp::sext_b:
            case IrOp::sext_h:
            case IrOp::rev8:
            case IrOp::clz:
            case IrOp::ctz:
            case IrOp::cpop:
            case IrOp::clzw:
            case IrOp::ctzw:
            case IrOp::cpopw:
                unary(insn);
                break;
            case IrOp::load:
                load_memory(insn);
                break;
            case IrOp::store:
                store_memory(insn);
                break;
            case IrOp::load_fp:
                load_fp(insn);
                break;
            case IrOp::store_fp:
                store_fp(insn);
                break;
            case IrOp::fp_binary:
                fp_binary(insn);
                break;
            case IrOp::fp_call:
                // The function works on the hart's state: it must find the
                // integer register it reads there, and what it writes is
                // read back from there.
                if (held(insn.a)) {
                    a.mov(home(insn.a), host(insn.a));
                }
                a.mov(x86::rdx, Imm(insn.imm));
                a.call(fp_trampoline_);
                if (held(insn.dst)) {
                    a.mov(host(insn.dst), home(insn.dst));
                }
                calls_fp_ = true;
                break;

            case IrOp::branch:
                retire(block);
                branch(insn, index);
                break;
            case IrOp::jump:
                store_constant(insn.dst, insn.imm);
                retire(block);
                go(insn.next, index);
                break;
            case IrOp::jump_indirect:
                retire(block);
                jump_indirect(insn);
                break;
            case IrOp::interpret:
                // The trampoline comes back only if the hart may stay in
                // compiled code, and with the instruction retired.
                a.mov(x86::edx, Imm(info_of(insn)));
                a.call(trampoline_);
                if (insn.next.exists) {
                    retire(block);
                    go(insn.next, index);
                } else {
                    leave(runtime_.exit);
                }
                break;
            }
        }
    }

    /// The start of the region: is it the code for the hart as it is now?
    /// The context must be the one it was compiled for (IMP-JIT-006), and
    /// the fetch TLB must hold its page, at the host address its
    /// instructions were read from. That is where the interpreter would
    /// fetch from without its slow path, so both tiers walk the page tables
    /// at the same moments.
    void entry() {
        a.cmp(field(offsetof(HartState, jit_context), 4), Imm(region_.context));
        a.jne(refused_);
        const u32 mode = region_.context & context::privilege_mask;
        const std::size_t tlb = mode == privilege::machine ? 2 : mode;
        const std::size_t index = (region_.page >> platform::page_shift) % HartState::tlb_entries;
        const std::size_t entry_offset =
            offsetof(HartState, fetch_tlb) +
            (tlb * HartState::tlb_entries + index) * sizeof(HartState::FetchTlbEntry);
        a.mov(x86::rax, Imm(region_.page));
        a.cmp(field(entry_offset + offsetof(HartState::FetchTlbEntry, tag)), x86::rax);
        a.jne(refused_);
        a.mov(x86::rax, Imm(page_addend_));
        a.cmp(field(entry_offset + offsetof(HartState::FetchTlbEntry, addend)), x86::rax);
        a.jne(refused_);
        reload();
        if (region_.entry != 0) {
            a.jmp(blocks_[region_.entry]);
        }
    }

    /// The ways out to known addresses. Each jumps through its link, which
    /// leads to the code after it until the hart has found where the
    /// address's compiled code is.
    bool exits() {
        // More ways out appear only while blocks are emitted.
        for (const Exit& exit : exits_) {
            const u32 slot = runtime_.next_link->fetch_add(1, std::memory_order_relaxed);
            if (slot >= runtime_.link_count) {
                return false;
            }
            compiled_.links.push_back(Link{slot, 0});
            a.bind(exit.label);
            write_back();
            a.mov(x86::rax, Imm(reinterpret_cast<std::uintptr_t>(runtime_.links + slot)));
            a.jmp(x86::ptr(x86::rax, 0, 8));
            a.bind(exit.unresolved);
            a.mov(x86::rax, Imm(exit.pc));
            a.mov(field(offsetof(HartState, pc)), x86::rax);
            a.mov(field(offsetof(HartState, jit_exit), 4), Imm(slot));
            leave(runtime_.exit_storing_clock);
        }
        return true;
    }

    /// What the whole region shares.
    void shared() {
        // Entered and refused: nothing of the guest's is in a register yet.
        a.bind(refused_);
        a.mov(x86::rax, Imm(entry_pc_));
        a.mov(field(offsetof(HartState, pc)), x86::rax);
        a.mov(field(offsetof(HartState, jit_exit), 4), Imm(HartState::exit_refused));
        leave(runtime_.exit_storing_clock);

        // Short of budget before the block at the offset in eax.
        a.bind(budget_);
        write_back();
        a.mov(x86::rcx, Imm(region_.page));
        a.or_(x86::rax, x86::rcx);
        a.mov(field(offsetof(HartState, pc)), x86::rax);
        a.mov(field(offsetof(HartState, jit_exit), 4), Imm(HartState::exit_budget));
        leave(runtime_.exit_storing_clock);

        // The trampoline to the interpreter, for the instruction that edx
        // describes. The interpreter works on the hart's state, so that is
        // brought up to date first, and everything held in a register is
        // read again afterwards. If the hart must leave compiled code its
        // state is already complete.
        a.bind(trampoline_);
        write_back();
        a.mov(x86::rax, Imm(region_.page));
        a.mov(field(offsetof(HartState, pc)), x86::rax);
        a.mov(argument1.r32(), x86::edx);
        a.mov(argument2, clock);
        a.lea(argument0, x86::ptr(state, -bias));
        a.sub(x86::rsp, Imm(frame));
        a.mov(x86::rax, Imm(reinterpret_cast<std::uintptr_t>(runtime_.interpret)));
        a.call(x86::rax);
        a.add(x86::rsp, Imm(frame));
        const Label leaving = a.new_label();
        a.test(x86::eax, x86::eax);
        a.jnz(leaving);
        reload();
        a.ret();
        a.bind(leaving);
        a.add(x86::rsp, Imm(8)); // the return address
        leave(runtime_.exit);

        // The trampoline to the interpreter's floating-point function, for
        // the instruction in rdx. It neither traps nor touches anything but
        // registers of the hart's state, so nothing is written back: only
        // the guest registers held in host registers that a call may
        // change are kept through it.
        if (calls_fp_) {
            a.bind(fp_trampoline_);
            std::vector<x86::Gp> kept;
            for (u8 reg = 1; reg < 32; ++reg) {
                if (held(reg) && static_cast<u8>(region_.host[reg]) >= preserved_by_calls) {
                    kept.push_back(host(reg));
                }
            }
            for (const x86::Gp& reg : kept) {
                a.push(reg);
            }
            // rsp was 8 short of aligned on the way in.
            const i32 space = frame - 8 + (kept.size() % 2 == 0 ? 8 : 0);
            if (argument1.id() != x86::rdx.id()) {
                a.mov(argument1, x86::rdx);
            }
            a.lea(argument0, x86::ptr(state, -bias));
            if (space != 0) {
                a.sub(x86::rsp, Imm(space));
            }
            a.mov(x86::rax, Imm(reinterpret_cast<std::uintptr_t>(runtime_.compute_fp)));
            a.call(x86::rax);
            if (space != 0) {
                a.add(x86::rsp, Imm(space));
            }
            for (std::size_t index = kept.size(); index-- > 0;) {
                a.pop(kept[index]);
            }
            a.ret();
        }
    }

    const Region& region_;
    u64 entry_pc_;
    u64 page_addend_;
    const Runtime& runtime_;
    Compiled& compiled_;
    asmjit::CodeHolder code_;
    Failure failure_;
    x86::Assembler a;
    Label trampoline_;
    Label fp_trampoline_;
    bool calls_fp_ = false;
    Label refused_;
    Label budget_;
    std::vector<Label> blocks_;
    std::vector<Label> short_of_budget_;
    std::vector<Slow> slow_;
    std::vector<Fix> fixes_;
    std::vector<Exit> exits_;
    std::unordered_map<u64, std::size_t> exit_of_;
};

} // namespace

Features backend_features() {
    const auto& cpu = asmjit::CpuInfo::host().features().x86();
    Features features;
    features.count_leading_zeros = cpu.has_lzcnt();
    features.count_trailing_zeros = cpu.has_bmi();
    features.count_ones = cpu.has_popcnt();
    features.floating_point = true;
    return features;
}

unsigned backend_host_registers() {
    return static_cast<unsigned>(std::size(allocatable));
}

bool emit_stubs(Stubs& stubs) {
    asmjit::CodeHolder code;
    Failure failure;
    code.init(asmjit::Environment::host());
    code.set_error_handler(&failure);
    x86::Assembler a(&code);

    // void enter(HartState* state, const void* code)
    const Label enter = a.new_label();
    const Label exit_storing_clock = a.new_label();
    const Label exit = a.new_label();
    // Something before the function, which is not a function's signature:
    // a sanitizer that checks the type of what a pointer calls looks there.
    for (int index = 0; index < 16; ++index) {
        a.int3();
    }
    a.bind(enter);
    for (const x86::Gp& reg : saved) {
        a.push(reg);
    }
    a.sub(x86::rsp, Imm(frame));
    a.lea(state, x86::ptr(argument0, bias));
    a.mov(clock, x86::ptr(state, at(offsetof(HartState, clock)), 8));
    a.jmp(argument1);

    a.bind(exit_storing_clock);
    a.mov(x86::ptr(state, at(offsetof(HartState, clock)), 8), clock);
    a.bind(exit);
    a.add(x86::rsp, Imm(frame));
    for (std::size_t index = std::size(saved); index-- > 0;) {
        a.pop(saved[index]);
    }
    a.ret();

    if (!take(code, failure, stubs.code)) {
        return false;
    }
    stubs.enter = static_cast<u32>(code.label_offset(enter));
    stubs.exit_storing_clock = static_cast<u32>(code.label_offset(exit_storing_clock));
    stubs.exit = static_cast<u32>(code.label_offset(exit));
    return true;
}

bool emit_region(const Region& region, u64 entry_pc, u64 page_addend, const Runtime& runtime,
                 Compiled& compiled) {
    Emitter emitter(region, entry_pc, page_addend, runtime, compiled);
    return emitter.run();
}

} // namespace mym::jit
