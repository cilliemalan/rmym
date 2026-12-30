#pragma once

#include <atomic>
#include <vector>

#include "core/hart.hpp"
#include "core/jit/ir.hpp"

/// What a backend is to the rest of the JIT (IMP-JIT-011): it turns a region
/// into machine code for one host architecture. There is one per
/// architecture, in backend_<architecture>.cpp, and a build has at most one.
///
/// The code it emits is position-independent, so that it can be made on any
/// thread and placed in the code cache afterwards. It keeps to these rules,
/// which the runtime relies on:
///
/// - A region is entered at its first byte, from the entry stub or by a jump
///   from another region, with the hart's clock in a register and nothing
///   else of the guest's. It checks that it was compiled for the hart as it
///   is now and that its page is still where it was when it was compiled,
///   and otherwise leaves at once with HartState::exit_refused.
/// - Before each block it checks that the block's instructions fit in what
///   is left of the hart's budget, and otherwise leaves with
///   HartState::exit_budget (IMP-JIT-021, IMP-JIT-022).
/// - Wherever it leaves, the hart's state is that of an instruction boundary
///   (IMP-SEAM-002, IMP-JIT-026).
namespace mym::jit {

/// The function compiled code calls to have the interpreter execute one
/// instruction: the one at `info & 0xfff` in the page whose address is in
/// the hart's pc, the hart's clock being `clock` plus `info >> 16`. Returns
/// whether the hart must leave compiled code.
using InterpretFunction = u64 (*)(HartState* state, u32 info, u64 clock);

/// The function compiled code calls for a floating-point computation it does
/// not do itself: Hart::compute_fp_for_compiled.
using ComputeFunction = void (*)(HartState* state, u64 instruction);

/// The addresses compiled code refers to, fixed for the life of a code cache.
struct Runtime {
    /// Leaves compiled code, storing the clock first, or not.
    const u8* exit_storing_clock = nullptr;
    const u8* exit = nullptr;
    InterpretFunction interpret = nullptr;
    ComputeFunction compute_fp = nullptr;
    /// The links: for each, the address its jump goes to.
    const void* const* links = nullptr;
    u32 link_count = 0;
    /// The number of the next link not yet used by any region.
    std::atomic<u32>* next_link = nullptr;
};

/// A link of a region: a jump out of it to a known address, which goes
/// straight to that address's compiled code once the hart has found it.
struct Link {
    u32 slot = 0;
    /// Where in the region's code the jump goes until then.
    u32 unresolved = 0;
};

struct Compiled {
    std::vector<u8> code;
    std::vector<Link> links;
};

/// The stubs every region shares: `enter` is a function,
/// void(HartState*, const void* code), that runs compiled code until it
/// leaves; the other two are where it leaves by.
struct Stubs {
    std::vector<u8> code;
    u32 enter = 0;
    u32 exit_storing_clock = 0;
    u32 exit = 0;
};

/// What this host's processor lets the backend do.
Features backend_features();

/// How many guest registers a region can hold in host registers.
unsigned backend_host_registers();

/// Assembles the shared stubs. Returns false if it could not.
bool emit_stubs(Stubs& stubs);

/// Assembles a region, whose page was at `page_addend` plus its virtual
/// address when it was read. Returns false if it could not: the assembler
/// failed, or no links are left.
bool emit_region(const Region& region, u64 entry_pc, u64 page_addend, const Runtime& runtime,
                 Compiled& compiled);

} // namespace mym::jit
