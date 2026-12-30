// How a hart moves between the tiers: Hart::run, which runs compiled code
// where there is some and the interpreter where there is not, and what
// compiled code calls back into.
#include <algorithm>
#include <utility>

#include "core/hart.hpp"
#include "core/jit/jit.hpp"

namespace mym {

void Hart::attach_jit(jit::Jit* jit, u32 threshold) noexcept {
    jit_ = jit;
    jit_threshold_ = std::clamp<u32>(threshold, 1, 0xffff);
    forget_compiled();
    flush_tlb(); // pages it protects may be cached as writable
}

void Hart::forget_compiled() noexcept {
    for (JumpCacheEntry& entry : jump_cache) {
        entry = JumpCacheEntry{no_address, nullptr};
    }
    jit_exit = exit_plain;
    if (jit_ != nullptr) {
        retirements_seen_ = jit_->retirements();
    }
}

void Hart::note_write(RamWrite& held, u64 physical, u64 length) {
    if (jit_ == nullptr) {
        return;
    }
    const u32 before = jit_->retirements();
    jit_->before_write(held, physical, length);
    if (group_ != nullptr && jit_->retirements() != before) {
        // The other harts may be inside what was retired: each leaves
        // compiled code at its next check and finds it gone (IMP-JIT-023).
        for (u32 index = 0; index < group_->count; ++index) {
            if (Hart& other = group_->harts[index]; &other != this) {
                other.kick();
            }
        }
    }
}

void Hart::post(u32 bits, const Hart* from) noexcept {
    if (from != nullptr) {
        posted_clock_.store(from->clock, std::memory_order_seq_cst);
    }
    // The hart stores stop_at and then loads `posted`; this is the mirror of
    // that, so one of the two always sees the other, and nothing posted is
    // lost. The same holds of a hart about to block, and `blocked`.
    posted.fetch_or(bits, std::memory_order_seq_cst);
    stop_at.store(0, std::memory_order_seq_cst);
    if (group_ != nullptr && group_->blocked.load(std::memory_order_seq_cst) != 0) {
        const std::lock_guard lock(group_->mutex);
        group_->changed.notify_all();
    }
}

void Hart::revoke_writes() noexcept {
    if (jit_ == nullptr) {
        return;
    }
    for (auto& mode : tlb) {
        for (TlbEntry& entry : mode) {
            if (entry.write_tag != no_page &&
                jit_->is_protected(bus_.address_of(host_address(entry.write_tag + entry.addend)))) {
                entry.guarded_tag = entry.write_tag;
                entry.write_tag = no_page;
            }
        }
    }
}

/// Has stores to a page of host memory noticed, now that compiled code is
/// being made from it (IMP-INV-001): they take the slow path from now on.
void Hart::revoke_write(const u8* host_page) noexcept {
    const u64 page = reinterpret_cast<std::uintptr_t>(host_page);
    for (auto& mode : tlb) {
        for (TlbEntry& entry : mode) {
            if (entry.write_tag != no_page && entry.write_tag + entry.addend == page) {
                entry.guarded_tag = entry.write_tag;
                entry.write_tag = no_page;
            }
        }
    }
}

void Hart::run(bool compiled) {
    if (jit_ == nullptr || !compiled) {
        interpret();
        return;
    }
    run_tiered();
}

/// The compiled code to run from pc, or null if there is none, which is when
/// the interpreter must run: nothing is compiled there yet, or nothing can
/// be, or the interpreter itself would have to walk the page tables to
/// fetch from there.
///
/// `link` is the link the hart left compiled code by, if it did: it is
/// resolved to what is found. With `trust_cache` false the jump cache is not
/// believed, because it has just led to code that refused the hart.
const void* Hart::find_compiled(bool trust_cache, i32 link) {
    const JumpCacheEntry& cached = jump_cache[(pc >> 1) % jump_cache_entries];
    if (trust_cache && link < 0 && cached.pc == pc) {
        return cached.code;
    }
    const u64 offset = pc & (platform::page_size - 1);
    const u64 page = pc - offset;
    const FetchTlbEntry& fetch = fetch_tlb_[(pc >> platform::page_shift) % tlb_entries];
    const void* code = nullptr;
    if (fetch.tag == page && offset <= platform::page_size - 4) {
        const jit::Key key{pc, fetch.addend, jit_context};
        jit::Entry entry;
        jit::Jit::Found found = jit_->find(key, entry);
        if (found != jit::Jit::Found::code) {
            const u8* const host_page = host_address(page + fetch.addend);
            const u64 physical = bus_.address_of(host_page);
            jit::Jit::Asked asked = jit::Jit::Asked::nothing;
            if (jit_->forced()) {
                if (found == jit::Jit::Found::nothing) {
                    // INT-CFG-003: compiled before it first runs.
                    if (const auto made = jit_->compile_now(key, physical, host_page, asked)) {
                        entry = *made;
                        found = jit::Jit::Found::code;
                    }
                    if (jit_->retirements() != retirements_seen_) {
                        // The cache was discarded to make room, and the
                        // links with it.
                        forget_compiled();
                        link = exit_plain;
                    }
                }
            } else {
                u16& heat = heat_[(pc >> 1) % heat_entries];
                if (++heat >= jit_threshold_) {
                    heat = 0;
                    if (found == jit::Jit::Found::nothing) {
                        asked = jit_->request(key, physical, host_page);
                    }
                }
            }
            if (asked == jit::Jit::Asked::newly_protected) {
                revoke_write(host_page);
            }
        }
        if (found == jit::Jit::Found::code) {
            code = entry.code;
            if (link >= 0) {
                jit_->link(link, key, entry);
            }
        }
    }
    JumpCacheEntry& slot = jump_cache[(pc >> 1) % jump_cache_entries];
    if (code != nullptr) {
        slot = JumpCacheEntry{pc, code};
    } else if (slot.pc == pc) {
        slot = JumpCacheEntry{no_address, nullptr};
    }
    return code;
}

void Hart::run_tiered() {
    jit::Jit& jit = *jit_;
    const bool forced = jit.forced();
    // How the hart last left compiled code, while that still bears on where
    // it is now.
    i32 left_by = exit_plain;
    for (;;) {
        if (clock >= stop_at.load(std::memory_order_relaxed)) {
            return;
        }
        if (jit.sync_wanted()) [[unlikely]] {
            // Something waits for every hart: a page to be compiled from,
            // or a full cache. The machine sees to it, before anything more
            // runs here.
            end_burst();
            return;
        }
        if (jit.has_results()) {
            jit.publish();
        }
        if (jit.retirements() != retirements_seen_) {
            forget_compiled();
            left_by = exit_plain;
        }

        const void* const code = find_compiled(left_by != exit_refused, left_by);
        left_by = exit_plain;
        if (code != nullptr) {
            jit_exit = exit_plain;
            tlb_flushed_ = false;
            jit.enter()(this, code);
            if (jit_exception_) {
                std::rethrow_exception(std::exchange(jit_exception_, nullptr));
            }
            left_by = jit_exit;
            if (left_by == exit_budget) {
                // IMP-JIT-022: what is left of the budget is less than the
                // next block, and the interpreter finishes it.
                interpret();
                return;
            }
            continue;
        }
        if (jit.sync_wanted()) [[unlikely]] {
            continue;
        }
        if (forced) {
            interpret_one();
        } else {
            interpret_to_arrival();
        }
    }
}

u64 Hart::interpret_for_compiled(HartState* state, u32 info, u64 clock_base) noexcept {
    Hart& hart = *static_cast<Hart*>(state);
    // Compiled code left the address of its page in pc.
    hart.pc += info & (platform::page_size - 1);
    hart.clock = clock_base + (info >> 16);
    hart.jit_exit = exit_plain;
    const u64 traps_before = hart.unretired;
    const u32 context_before = hart.jit_context;
    hart.tlb_flushed_ = false;
    try {
        hart.execute_one();
    } catch (...) {
        hart.jit_exception_ = std::current_exception();
        return 1;
    }
    // Compiled code goes on only if it is still the code for the hart, and
    // the hart has no reason to return to the machine.
    const bool stay = hart.unretired == traps_before && hart.jit_context == context_before &&
                      !hart.tlb_flushed_ && hart.jit_->retirements() == hart.retirements_seen_ &&
                      hart.clock < hart.stop_at.load(std::memory_order_relaxed);
    return stay ? 0 : 1;
}

void Hart::compute_fp_for_compiled(HartState* state, u64 instruction) noexcept {
    Hart& hart = *static_cast<Hart*>(state);
    // Compiled only where it is legal, so what this returns is known.
    hart.compute_fp(static_cast<Op>(instruction >> 32), static_cast<u32>(instruction));
    hart.x[0] = 0;
}

} // namespace mym
