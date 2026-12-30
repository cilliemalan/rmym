# A region stays in its page, and is known by where that page is in memory

A region was to be the code reachable from an entry point by direct branches, compiled for a translation context of privilege mode, address-translation mode and root page table. Two things were wrong with that. Code that crosses a page boundary depends on two translations, either of which a guest can change, so every way of entering it and staying in it would have to check both. And a root page table in the context means compiling the same code again for every process that maps it, which is most of what an operating system runs.

So a region never leaves the 4 KiB page its entry point is in: a branch out of the page is a way out of the region. And compiled code is found by the address of its entry point, the privilege mode and CSR state it assumed, and where its page is in host memory, which is to say in physical memory. Each time a region is entered it checks that the hart's fetch TLB still holds its virtual page at that place. `satp` is not looked at: two address spaces that map a virtual page to the same physical page share its compiled code, and two that map it differently each have their own.

## Consequences

The check at entry is the one the interpreter makes to fetch without its slow path, so compiled code runs exactly when the interpreter would not have walked the page tables, and the tiers consult the page tables at the same moments. A guest that changes a mapping without flushing sees the same stale or fresh translation in either tier.

Invalidation is by physical page: a write is checked against what was compiled from the page it lands in, and nothing else needs to be found.

A loop or a function that spans a page boundary is two regions with a jump between them, through a link that goes straight to the other once it is resolved. Regions are smaller than they could be, and what a register allocator can do across them is limited to one region at a time.

An instruction that itself crosses a page boundary belongs to no region. The interpreter executes it.
