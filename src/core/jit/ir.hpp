#pragma once

#include <array>
#include <vector>

#include "core/bits.hpp"
#include "core/platform.hpp"

/// The JIT's intermediate representation (IMP-JIT-010): what a region of
/// guest code is lowered to, what the optimisations work on, and what a
/// backend turns into machine code.
///
/// It stays close to the guest. An operand is a guest integer register or a
/// constant, so there are no temporaries to allocate: the register allocator
/// only decides which guest registers live in host registers while the region
/// runs. Whatever has no operation here is an `interpret`, which hands that
/// one instruction to the interpreter, so the two tiers cannot disagree about
/// it (IMP-SEAM-003).
namespace mym::jit {

enum class IrOp : u8 {
    /// Nothing: an instruction that does nothing, or one optimised away. It
    /// still retires.
    nop,
    /// dst = imm.
    set,
    /// dst = a.
    mov,

    // dst = a OP b, where b is a register or `imm`.
    add,
    sub,
    and_,
    or_,
    xor_,
    shl,
    shr,
    sar,
    slt,
    sltu,
    addw,
    subw,
    shlw,
    shrw,
    sarw,
    mul,
    mulh,
    mulhsu,
    mulhu,
    mulw,
    div,
    divu,
    rem,
    remu,
    divw,
    divuw,
    remw,
    remuw,
    sh1add,
    sh2add,
    sh3add,
    add_uw,
    sh1add_uw,
    sh2add_uw,
    sh3add_uw,
    shl_uw,
    andn,
    orn,
    xnor,
    min,
    minu,
    max,
    maxu,
    rol,
    ror,
    rolw,
    rorw,
    bclr,
    bext,
    binv,
    bset,
    czero_eqz,
    czero_nez,

    // dst = OP a.
    sext_b,
    sext_h,
    rev8,
    clz,
    ctz,
    cpop,
    clzw,
    ctzw,
    cpopw,

    /// dst = the `size` bytes at a + disp, sign-extended if `is_signed`.
    load,
    /// The `size` bytes at a + disp = b.
    store,
    /// Floating-point register `dst` = the `size` bytes at a + disp, boxed.
    load_fp,
    /// The `size` bytes at a + disp = the low bytes of floating-point
    /// register `b`.
    store_fp,
    /// A floating-point computation that the backend may do itself: `fp` says
    /// which, on floating-point registers dst, a and b, in double precision
    /// or, with `size` 4, single.
    fp_binary,
    /// Any other floating-point computation, done by the function the
    /// interpreter does it with: `imm` holds the instruction in its low half
    /// and what the decoder calls it in its high half. It reads integer
    /// register `a` or writes integer register `dst`, if either is not 0,
    /// and floating-point registers; it cannot trap.
    fp_call,

    // The rest end a block.
    /// Goes to `taken` if a COND b, and to `next` otherwise.
    branch,
    /// Goes to `next`.
    jump,
    /// dst = the address after the instruction, then goes to (a + disp) with
    /// its low bit cleared.
    jump_indirect,
    /// Has the interpreter execute the instruction, which may trap, and then
    /// goes to `next`, if it has one.
    interpret,
};

/// The condition of a branch.
enum class Cond : u8 { eq, ne, lt, ge, ltu, geu };

/// What an fp_binary computes.
enum class FpOp : u8 { add, sub, mul, div };

/// Where control goes: a block of the region, or an address outside it.
struct Target {
    /// The index of a block, or -1.
    i32 block = -1;
    /// The guest address, in either case.
    u64 pc = 0;
    /// Whether there is anywhere to go at all.
    bool exists = false;
};

struct Insn {
    IrOp op = IrOp::nop;
    /// The guest register written, or 0 for none.
    u8 dst = 0;
    /// Guest registers read. Register 0 reads as zero.
    u8 a = 0;
    u8 b = 0;
    /// `imm` stands in for b.
    bool b_is_imm = false;
    bool is_signed = false;
    u8 size = 0;
    /// The length of the guest instruction in bytes.
    u8 length = 4;
    Cond cond = Cond::eq;
    FpOp fp = FpOp::add;
    /// Where in its page the guest instruction is.
    u16 at = 0;
    /// How many guest instructions of the block come before it.
    u16 index = 0;
    i64 imm = 0;
    i64 disp = 0;
    Target taken;
    Target next;
};

struct Block {
    /// Where in the page it starts.
    u16 start = 0;
    /// How many guest instructions it retires when it runs to its end.
    u16 count = 0;
    /// Whether a branch leads back to it or to an earlier block from it or a
    /// later one: an approximation of being in a loop.
    bool in_loop = false;
    std::vector<Insn> insns;
};

/// A set of guest integer registers.
using RegSet = u32;

/// A region (IMP-JIT-001): the guest code reachable from one entry point by
/// direct branches, within one page and within limits on size.
struct Region {
    /// The virtual address of the page.
    u64 page = 0;
    /// The translation context it is compiled for (IMP-JIT-006).
    u32 context = 0;
    /// The index of the block the entry point starts.
    u32 entry = 0;
    /// In order of address.
    std::vector<Block> blocks;
    /// Which bytes of the page it was made from, a bit for every two.
    std::array<u64, platform::page_size / 2 / 64> coverage{};
    /// How many guest instructions it holds.
    u32 instructions = 0;

    // What the register allocator decides.
    /// For each guest register, the number of the host register that holds
    /// it while the region runs, in the backend's order of preference, or -1
    /// if it stays in the hart.
    std::array<i8, 32> host{};
    /// The guest registers held in host registers.
    RegSet allocated = 0;
    /// Those of them that the region may write, and so must write back.
    RegSet dirty = 0;
};

/// The bits of a translation context: what compiled code assumes of a hart.
namespace context {
/// The privilege mode, which also selects the fetch TLB.
inline constexpr u32 privilege_mask = 3;
/// The number of the data TLB.
inline constexpr unsigned data_tlb_shift = 2;
inline constexpr u32 data_tlb_mask = 3;
/// Floating point is switched on (mstatus.FS is not Off).
inline constexpr u32 fp_enabled = 1u << 4;
/// frm holds a rounding mode.
inline constexpr u32 frm_valid = 1u << 5;
/// Landing pads are enforced in this privilege mode.
inline constexpr u32 landing_pads = 1u << 6;
} // namespace context

/// What a backend can do without the interpreter's help, which decides how
/// some instructions are lowered.
struct Features {
    bool count_leading_zeros = false;
    bool count_trailing_zeros = false;
    bool count_ones = false;
    /// Floating-point loads, stores and arithmetic.
    bool floating_point = false;
};

/// Limits on a region.
inline constexpr u32 max_region_instructions = 512;

/// Builds the region that starts at `entry`, an offset into the page whose
/// bytes are `page_bytes`, without optimising it. Returns false if there is
/// nothing there to compile: the entry point is not an instruction that
/// lies wholly in the page.
bool build_region(const u8* page_bytes, u64 page, u32 entry, u32 context, const Features& features,
                  Region& region);

/// Optimises a region: folds constants and simplifies what that leaves.
void optimize(Region& region);

/// Decides which guest registers live in host registers (IMP-JIT-011), given
/// how many host registers the backend can give.
void allocate_registers(Region& region, unsigned host_registers);

} // namespace mym::jit
