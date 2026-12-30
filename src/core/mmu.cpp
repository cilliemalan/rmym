// Address translation and protection for a hart: the Sv39 page-table walk,
// PMP, and the slow paths of memory access that fill the software TLB
// (IMP-MEM-001 to IMP-MEM-003).
//
// A virtual address becomes a physical one here, and a physical address
// becomes a host address only through Bus, which checks it against the memory
// map. Nothing else in the hart forms a host address.
#include "core/hart.hpp"

#include "core/jit/jit.hpp"

namespace mym {

namespace {

constexpr u64 page_offset_mask = platform::page_size - 1;

// Page-table entry fields.
constexpr u64 pte_valid = u64{1} << 0;
constexpr u64 pte_read = u64{1} << 1;
constexpr u64 pte_write = u64{1} << 2;
constexpr u64 pte_execute = u64{1} << 3;
constexpr u64 pte_user = u64{1} << 4;
constexpr u64 pte_accessed = u64{1} << 6;
constexpr u64 pte_dirty = u64{1} << 7;
constexpr unsigned pte_ppn_shift = 10;
constexpr u64 pte_ppn_mask = (u64{1} << 44) - 1;
/// Bits 63:54 belong to extensions the machine does not implement (Svnapot,
/// Svpbmt) or are reserved, and must be zero.
constexpr u64 pte_reserved = ~u64{0} << 54;

constexpr int sv39_levels = 3;
constexpr unsigned sv39_index_bits = 9;
constexpr unsigned sv39_address_bits = 39;

constexpr u8 bit(Access access) noexcept {
    return static_cast<u8>(access);
}

constexpr u8 all_access = bit(Access::read) | bit(Access::write) | bit(Access::execute);

constexpr u64 access_fault(Access access) noexcept {
    return access == Access::execute ? cause::fetch_access
           : access == Access::read  ? cause::load_access
                                     : cause::store_access;
}

constexpr u64 page_fault(Access access) noexcept {
    return access == Access::execute ? cause::fetch_page_fault
           : access == Access::read  ? cause::load_page_fault
                                     : cause::store_page_fault;
}

} // namespace

// --- PMP ----------------------------------------------------------------------

/// Whether PMP lets `mode` make an access to [physical, physical + length).
/// The lowest-numbered entry that matches any byte decides, and it must match
/// every byte. With no match M-mode may, and the other modes may not.
bool Hart::pmp_allows(u64 physical, u64 length, Access access, u32 mode) const noexcept {
    if (!pmp_active_) {
        return mode == privilege::machine;
    }
    const u64 end = physical + length;
    for (unsigned index = 0; index < pmp::entries; ++index) {
        if (physical >= pmp_last_[index] || end <= pmp_first_[index]) {
            continue;
        }
        if (physical < pmp_first_[index] || end > pmp_last_[index]) {
            return false;
        }
        const u8 config = pmpcfg[index];
        if (mode == privilege::machine && (config & pmp::lock) == 0) {
            return true;
        }
        return (config & bit(access)) != 0; // Access values are the R, W and X bits
    }
    return mode == privilege::machine;
}

/// The Access kinds PMP allows `mode` on every byte of the page at `page`, or
/// none if an entry's boundary divides the page, so that the page cannot be
/// cached as a whole.
u8 Hart::pmp_page_permissions(u64 page, u32 mode) const noexcept {
    const u8 unmatched = mode == privilege::machine ? all_access : u8{0};
    if (!pmp_active_) {
        return unmatched;
    }
    const u64 end = page + platform::page_size;
    for (unsigned index = 0; index < pmp::entries; ++index) {
        if (page >= pmp_last_[index] || end <= pmp_first_[index]) {
            continue;
        }
        if (page < pmp_first_[index] || end > pmp_last_[index]) {
            return 0;
        }
        const u8 config = pmpcfg[index];
        if (mode == privilege::machine && (config & pmp::lock) == 0) {
            return all_access;
        }
        return config & all_access;
    }
    return unmatched;
}

// --- Translation --------------------------------------------------------------

/// Walks the Sv39 page table for `address` as `mode` (S or U). Returns 0 and
/// fills `mapping`, or returns the cause of the exception.
///
/// Accessed and dirty bits are never set here: a page that needs one set
/// faults (BEH-ARCH-004).
u64 Hart::walk(u64 address, Access access, u32 mode, Mapping& mapping) const noexcept {
    if (sext(address, sv39_address_bits) != address) {
        return page_fault(access);
    }
    u64 table = (satp & satp::ppn) << platform::page_shift;
    for (int level = sv39_levels - 1; level >= 0; --level) {
        const unsigned shift =
            platform::page_shift + sv39_index_bits * static_cast<unsigned>(level);
        const u64 entry_address = table + ((address >> shift) & 0x1ff) * 8;
        // The walk reads page tables as S-mode, whatever mode the access is
        // made in, and a table outside RAM is an access fault.
        if (!pmp_allows(entry_address, 8, Access::read, privilege::supervisor)) {
            return access_fault(access);
        }
        const u8* const entry = bus_.ram(entry_address, 8);
        if (entry == nullptr) {
            return access_fault(access);
        }
        const u64 pte = load_le<u64>(entry);
        const bool write_only = (pte & pte_read) == 0 && (pte & pte_write) != 0;
        if ((pte & pte_valid) == 0 || write_only || (pte & pte_reserved) != 0) {
            return page_fault(access);
        }
        const u64 ppn = (pte >> pte_ppn_shift) & pte_ppn_mask;
        if ((pte & (pte_read | pte_execute)) == 0) {
            // A pointer to the next level.
            if ((pte & (pte_dirty | pte_accessed | pte_user)) != 0) {
                return page_fault(access);
            }
            table = ppn << platform::page_shift;
            continue;
        }

        const u64 offset_mask = (u64{1} << shift) - 1;
        if (((ppn << platform::page_shift) & offset_mask) != 0) {
            return page_fault(access); // a misaligned superpage
        }
        u8 permissions = 0;
        if ((pte & pte_accessed) != 0) {
            const bool readable = (pte & pte_read) != 0 ||
                                  ((mstatus & mstatus::mxr) != 0 && (pte & pte_execute) != 0);
            permissions |= readable ? bit(Access::read) : u8{0};
            permissions |=
                (pte & pte_write) != 0 && (pte & pte_dirty) != 0 ? bit(Access::write) : u8{0};
            permissions |= (pte & pte_execute) != 0 ? bit(Access::execute) : u8{0};
        }
        if ((pte & pte_user) != 0) {
            // S-mode reaches user pages only with SUM set, and never to
            // execute them.
            if (mode == privilege::supervisor) {
                permissions &=
                    (mstatus & mstatus::sum) != 0 ? static_cast<u8>(~bit(Access::execute)) : u8{0};
            }
        } else if (mode == privilege::user) {
            permissions = 0;
        }
        if ((permissions & bit(access)) == 0) {
            return page_fault(access);
        }
        mapping.physical = (ppn << platform::page_shift) | (address & offset_mask);
        mapping.permissions = permissions;
        return 0;
    }
    return page_fault(access);
}

/// Translates [address, address + length), which must lie in one page, for an
/// access by `mode`, and checks it against PMP. Returns 0 and fills
/// `mapping`, or returns the cause of the exception.
u64 Hart::translate_checked(u64 address, u64 length, Access access, u32 mode,
                            Mapping& mapping) const noexcept {
    const bool paged = mode != privilege::machine && (satp >> satp::mode_shift) == satp::mode_sv39;
    if (paged) {
        if (const u64 cause = walk(address, access, mode, mapping); cause != 0) {
            return cause;
        }
    } else {
        mapping.physical = address;
        mapping.permissions = all_access;
    }
    return pmp_allows(mapping.physical, length, access, mode) ? 0 : access_fault(access);
}

bool Hart::translate_or_fault(u64 address, u64 length, Access access, Mapping& mapping) noexcept {
    const u64 cause = translate_checked(address, length, access, access_privilege(access), mapping);
    if (cause != 0) {
        fault_cause_ = cause;
        fault_address_ = address;
        return false;
    }
    return true;
}

bool Hart::translate(u64 address, Access access, u64& physical) const noexcept {
    Mapping mapping;
    if (translate_checked(address, 1, access, access_privilege(access), mapping) != 0) {
        return false;
    }
    physical = mapping.physical;
    return true;
}

bool Hart::peek_instruction(u32& instruction) const noexcept {
    u32 bits = 0;
    for (unsigned half = 0; half < 2; ++half) {
        Mapping mapping;
        const u64 address = pc + u64{2} * half;
        if (translate_checked(address, 2, Access::execute, privilege, mapping) != 0) {
            return false;
        }
        const u8* const memory = bus_.ram(mapping.physical, 2);
        if (memory == nullptr) {
            return false;
        }
        bits |= static_cast<u32>(load_le<u16>(memory)) << (16 * half);
        if ((bits & 3) != 3) {
            break; // a compressed instruction has no second half
        }
    }
    instruction = bits;
    return true;
}

/// Caches the page of a translation that has just succeeded, for every kind
/// of access the page tables and PMP allow on the whole page. Pages outside
/// RAM are never cached: devices are reached only through the slow path
/// (IMP-MEM-005).
void Hart::tlb_fill(u64 address, Access access, const Mapping& mapping) {
    const u64 page = mapping.physical & ~page_offset_mask;
    const u8* const host_page = bus_.ram(page, platform::page_size);
    if (host_page == nullptr) {
        return;
    }
    const u8 permissions =
        mapping.permissions & pmp_page_permissions(page, access_privilege(access));
    const u64 virtual_page = address & ~page_offset_mask;
    const std::size_t index = (address >> platform::page_shift) % tlb_entries;
    const u64 addend = reinterpret_cast<std::uintptr_t>(host_page) - virtual_page;
    if (access == Access::execute) {
        fetch_tlb_[index] = FetchTlbEntry{
            (permissions & bit(Access::execute)) != 0 ? virtual_page : no_page, addend};
        return;
    }
    // Stores to a page are noticed while the trace logs them, and while
    // compiled code made from the page exists (IMP-INV-001).
    const bool writable = (permissions & bit(Access::write)) != 0;
    const bool guarded = store_logging_ || (jit_ != nullptr && jit_->is_protected(page));
    TlbEntry& entry = data_tlb_[index];
    entry.read_tag = (permissions & bit(Access::read)) != 0 ? virtual_page : no_page;
    entry.write_tag = writable && !guarded ? virtual_page : no_page;
    entry.guarded_tag = writable && guarded ? virtual_page : no_page;
    entry.addend = addend;
}

/// Host memory for a store of `size` bytes at `address`, which lies in one
/// page, if the TLB holds the page as one that may be written but whose
/// stores must be noticed; null otherwise. The store has then been noticed:
/// compiled code made from those bytes is retired. If nothing needs to
/// notice stores to the page any more, they go straight to it again.
u8* Hart::guarded_store_target(u64 address, unsigned size, RamWrite& held) {
    TlbEntry& entry = data_tlb_[(address >> platform::page_shift) % tlb_entries];
    if (entry.guarded_tag != (address & ~page_offset_mask)) {
        return nullptr;
    }
    u8* const memory = host_address(address + entry.addend);
    const u64 physical = bus_.address_of(memory);
    note_write(held, physical, size);
    if (!store_logging_ && !(jit_ != nullptr && jit_->is_protected(physical))) {
        entry.write_tag = entry.guarded_tag;
        entry.guarded_tag = no_page;
    }
    return memory;
}

// --- Slow paths ---------------------------------------------------------------

bool Hart::fetch_slow(u64 address, u32& instruction) {
    Mapping mapping;
    if (!translate_or_fault(address, 2, Access::execute, mapping)) {
        return false;
    }
    // Only RAM is executable.
    const u8* const low = bus_.ram(mapping.physical, 2);
    if (low == nullptr) {
        fault_cause_ = cause::fetch_access;
        fault_address_ = address;
        return false;
    }
    u32 bits = load_le<u16>(low);
    if ((bits & 3) == 3) {
        // The second half may be in the next page, with its own translation.
        const u64 second = address + 2;
        Mapping second_mapping{mapping.physical + 2, mapping.permissions};
        if ((second & page_offset_mask) == 0 &&
            !translate_or_fault(second, 2, Access::execute, second_mapping)) {
            return false;
        }
        const u8* const high = bus_.ram(second_mapping.physical, 2);
        if (high == nullptr) {
            fault_cause_ = cause::fetch_access;
            fault_address_ = second;
            return false;
        }
        bits |= static_cast<u32>(load_le<u16>(high)) << 16;
    }
    tlb_fill(address, Access::execute, mapping);
    instruction = bits;
    return true;
}

bool Hart::load_slow(u64 address, unsigned size, u64& value) {
    if ((address & page_offset_mask) + size > platform::page_size) {
        return access_split(address, size, Access::read, value);
    }
    Mapping mapping;
    if (!translate_or_fault(address, size, Access::read, mapping)) {
        return false;
    }
    if (!bus_.read(*this, mapping.physical, size, value)) {
        fault_cause_ = cause::load_access;
        fault_address_ = address;
        return false;
    }
    tlb_fill(address, Access::read, mapping);
    return true;
}

bool Hart::store_slow(u64 address, unsigned size, u64 value) {
    // Kept until the store is done, if it is to memory that compiled code
    // may be made from.
    RamWrite held;
    if ((address & page_offset_mask) + size > platform::page_size) {
        if (!access_split(address, size, Access::write, value)) {
            return false;
        }
    } else if (u8* const memory = guarded_store_target(address, size, held)) {
        // What the fast path would have done, had it been allowed to.
        switch (size) {
        case 1:
            *memory = static_cast<u8>(value);
            break;
        case 2:
            store_le(memory, static_cast<u16>(value));
            break;
        case 4:
            store_le(memory, static_cast<u32>(value));
            break;
        default:
            store_le(memory, value);
            break;
        }
    } else {
        Mapping mapping;
        if (!translate_or_fault(address, size, Access::write, mapping)) {
            return false;
        }
        note_write(held, mapping.physical, size);
        if (!bus_.write(*this, mapping.physical, size, value)) {
            fault_cause_ = cause::store_access;
            fault_address_ = address;
            return false;
        }
        tlb_fill(address, Access::write, mapping);
    }
    if (store_logging_) {
        logged_stores_.push_back(LoggedStore{address, value, size});
    }
    return true;
}

/// A load or store that crosses a page boundary (BEH-ARCH-001). Both pages
/// are translated before any byte moves, so that a fault in the second
/// leaves nothing stored in the first. The fault address is that of the
/// first byte in the page that faulted.
bool Hart::access_split(u64 address, unsigned size, Access access, u64& value) {
    const auto first_size =
        static_cast<unsigned>(platform::page_size - (address & page_offset_mask));
    Mapping first;
    Mapping second;
    if (!translate_or_fault(address, first_size, access, first) ||
        !translate_or_fault(address + first_size, size - first_size, access, second)) {
        return false;
    }
    RamWrite held;
    if (access == Access::write) {
        note_write(held, first.physical, first_size);
        note_write(held, second.physical, size - first_size);
    }
    u64 result = 0;
    for (unsigned index = 0; index < size; ++index) {
        const u64 physical =
            index < first_size ? first.physical + index : second.physical + (index - first_size);
        u64 byte = (value >> (8 * index)) & 0xff;
        const bool done = access == Access::read ? bus_.read(*this, physical, 1, byte)
                                                 : bus_.write(*this, physical, 1, byte);
        if (!done) {
            fault_cause_ = access_fault(access);
            fault_address_ = address + (index < first_size ? 0 : first_size);
            return false;
        }
        result |= byte << (8 * index);
    }
    if (access == Access::read) {
        value = result;
    }
    return true;
}

/// Host memory for an access of `size` bytes at `address`, which must not
/// cross a page: for the atomic instructions and cache-block zeroing, which
/// work on RAM only. Returns nullptr with the fault set if the access faults
/// or the memory is not RAM. The caller keeps `held` until it has written.
u8* Hart::ram_for(u64 address, unsigned size, Access access, u64& physical, RamWrite& held) {
    const TlbEntry& entry = data_tlb_[(address >> platform::page_shift) % tlb_entries];
    if ((access == Access::write ? entry.write_tag : entry.read_tag) ==
        (address & ~page_offset_mask)) {
        u8* const memory = host_address(address + entry.addend);
        physical = bus_.address_of(memory);
        return memory;
    }
    if (access == Access::write) {
        if (u8* const memory = guarded_store_target(address, size, held)) {
            physical = bus_.address_of(memory);
            return memory;
        }
    }
    Mapping mapping;
    if (!translate_or_fault(address, size, access, mapping)) {
        return nullptr;
    }
    u8* const memory = bus_.ram(mapping.physical, size);
    if (memory == nullptr) {
        fault_cause_ = access_fault(access);
        fault_address_ = address;
        return nullptr;
    }
    if (access == Access::write) {
        note_write(held, mapping.physical, size);
    }
    tlb_fill(address, access, mapping);
    physical = mapping.physical;
    return memory;
}

/// cbo.zero: zeroes the cache block that holds `address`.
bool Hart::zero_block(u64 address) {
    const u64 block = address & ~(cache_block_size - 1);
    u64 physical = 0;
    RamWrite held;
    u8* const memory = ram_for(block, cache_block_size, Access::write, physical, held);
    if (memory == nullptr) {
        return false;
    }
    std::memset(memory, 0, cache_block_size);
    if (store_logging_) {
        for (u64 offset = 0; offset < cache_block_size; offset += 8) {
            logged_stores_.push_back(LoggedStore{block + offset, 0, 8});
        }
    }
    return true;
}

/// The check the cache-block management instructions make: the block must be
/// readable RAM. They do nothing else, there being no cache. A failure is
/// reported as a store fault.
bool Hart::probe_block(u64 address) {
    Mapping mapping;
    if (!translate_or_fault(address, 1, Access::read, mapping)) {
        fault_cause_ =
            fault_cause_ == cause::load_page_fault ? cause::store_page_fault : cause::store_access;
        return false;
    }
    if (!bus_.in_ram(mapping.physical, 1)) {
        fault_cause_ = cause::store_access;
        fault_address_ = address;
        return false;
    }
    return true;
}

} // namespace mym
