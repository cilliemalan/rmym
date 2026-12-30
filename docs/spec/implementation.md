# Implementation

How mym is built to meet [`behaviour.md`](behaviour.md) and
[`interface.md`](interface.md). Conventions are those of `behaviour.md`.
Requirements here constrain the design; they are checked by review and by the
tests in [`verification.md`](verification.md).

## Components

| Component | Source | Role |
|---|---|---|
| `mymcore` | `src/core` | The emulator: harts, memory, devices, both tiers. Private static library. |
| `libmym` | `src/capi`, `include/mym/mym.h` | The C API over `mymcore`. Shared library. |
| `mym` | `src/cli` | Machine process and standalone runner, and what turns a container image into a disk. Uses `mym.h` only. |
| `mymcontainer` | `src/cli/container` | Reads a container image and writes its root disk. Private static library of the command line's; has nothing of the core in it. |
| `mymtest` | `tests` | Unit tests. Links `mymcore` and compiles the C API and control-protocol sources in. |
| GDB stub | to be added | Separate executable; a frontend that speaks the GDB remote protocol. |

- **IMP-GEN-001** The linking rules in `CLAUDE.md` hold: `mym` never links
  `mymcore`, and `mymtest` never links `libmym`.
- **IMP-GEN-002** Host-specific code (executable memory, shared memory, threads,
  process sandboxing, pipes) must sit behind small interfaces in its own source
  files, one implementation per host. The rest of `mymcore` is portable C++20.
- **IMP-GEN-003** Linux, macOS and Windows are supported hosts, on x86-64 and
  AArch64.
- **IMP-GEN-004** Third-party code is limited to googletest for tests and an
  assembler library for the JIT, which is asmjit
  ([ADR-0007](../adr/0007-asmjit-as-an-assembler-only.md)). Both are fetched at
  configure time and pinned: googletest to a release, and asmjit, which has no
  releases, to a commit. Moving a pin is a change of its own. The command
  line alone also has the decompressors of zlib and of zstd, for reading the
  layers of container images (IMP-CTR-001): their release archives are
  fetched and pinned in the same way, and the few files that decompress are
  built by rules of ours, not by the libraries' own build systems.
  `mymcore` and `libmym` have neither.

## Hart state and the tier seam

Both tiers operate on one representation of a hart, so that control can pass
between them at any instruction boundary.

- **IMP-SEAM-001** A hart's architectural state (integer and floating-point
  registers, program counter, CSRs, privilege mode, reservation, pending
  interrupts, retired-instruction count, remaining slice budget) lives in one
  structure with a fixed layout that both tiers read and write directly.
  As built it is `HartState` in `src/core/hart.hpp`, a standard-layout
  structure that `Hart` extends, with the offsets that matter asserted at
  compile time. It also holds what compiled code reads that is not
  architectural: the software TLBs, the jump cache, and the translation
  context.
- **IMP-SEAM-002** Compiled code may cache state in host registers inside a
  region, and must write it back before any point where the interpreter, a trap,
  or the frontend can observe the hart.
- **IMP-SEAM-003** Instruction semantics are defined once per instruction in a
  form both tiers consume, or, where a tier needs its own form, the two are
  covered by a tier-equivalence test for that instruction.
- **IMP-SEAM-004** Every path that retires an instruction must increment the
  retired-instruction count by exactly one, and every path that traps must not.

## Interpreter

- **IMP-INT-001** The interpreter must implement the whole of BEH-ISA-002 and
  BEH-ISA-003. It is the semantic reference inside mym: where the tiers differ,
  the JIT is wrong.
- **IMP-INT-002** The interpreter must be complete and verified before the JIT
  is started (see [Milestones](#milestones)).
- **IMP-INT-003** The interpreter may cache decoded instructions. Such a cache
  is invalidated by the same mechanism as compiled code (IMP-INV-001).
- **IMP-INT-004** The interpreter's loop tests one thing per instruction: the
  hart's clock against a stop point. Anything that can change which interrupt
  is deliverable, or that needs the machine's attention (a CSR write that
  affects interrupts, a device write, WFI, an expected landing pad, a stop
  request) moves the stop point to the present, and the machine re-evaluates
  interrupts, timer deadlines and stop reasons between such bursts.

- **IMP-INT-005** Arithmetic that hosts lack or disagree on is done in integer
  arithmetic, so that it is exact and the same on every host: conversion from
  floating point to integers, comparisons, minimum and maximum,
  classification, half-precision conversions, rounding to an integer in place,
  and the scalar cryptography functions.

As built, the instruction set is one table in `src/core/decode.hpp`: each
instruction's name, the layout of its operands, and the mask and match that
make a word that instruction. The decoder is derived from it: lookup tables
that say which instruction a word is, in one lookup for most of what programs
execute, and a function that also extracts the operands, which is the form the
JIT will take instructions in. `mymtest` checks the tables against a search of
the table of instructions itself. No word is classified anywhere else
(IMP-SEAM-003).

The interpreter fetches an instruction, expands it through a table to its
32-bit equivalent if it is compressed, has the decoder classify it, and
switches on the answer; it decodes every instruction it executes and keeps no
decoded cache. The loop is compiled twice from one source. One form is the
interpreter of a machine that has no JIT, or whose policy is
`interpreter-only`: it runs to the stop point and pays for nothing else. The
other is the interpreter of a hart that also runs compiled code, and returns
where execution arrives somewhere that may have compiled code or is due some
(IMP-JIT-002). Its loop executes by itself the instructions that only compute
on registers, and the loads and stores that the TLB lets go straight to host
memory. Everything else (a slow memory access, a CSR, an atomic, a privileged
instruction, floating-point computation, a trap) is a call out of the loop,
which keeps the loop's own state, the program counter and the clock among it,
in host registers. A hart's clock counts retired instructions, traps
and time skipped in WFI (BEH-TIME-008); `mtime` is the clock divided by *R*, so
the timer deadline is a clock value and a burst simply ends there.

Guest floating-point arithmetic is compiled C++ arithmetic on `float` and
`double`, built so that the compiler assumes nothing about the floating-point
environment. The host's rounding mode is the guest's `frm` for the length of a
slice, and the host's sticky exception flags are the guest's `fflags`: they are
collected only when the guest reads them or the slice ends, so an arithmetic
instruction costs nothing for flags. The caller's environment is saved and
restored around each slice (INT-C-005). What hosts disagree on is done in
integer arithmetic instead: conversion to integers, comparisons, minimum and
maximum, classification, and canonical NaNs. The invalid flag of a square root
or fused multiply-add of a signalling NaN is set that way too, since not every
host's library raises it. Fused multiply-add is `src/core/host/fma.hpp`: the
C++ library's, except with MSVC on AArch64, whose library computes it in
software with the wrong flags, where the host's instruction is used.

## Memory access

- **IMP-MEM-001** Both tiers translate guest virtual addresses through a
  per-hart software TLB. Guest address spaces are never mapped with the host
  MMU.
- **IMP-MEM-002** A TLB entry records separately whether its page may be read,
  written and executed without a slow path. The slow path performs the page-table
  walk, PMP check, device dispatch and fault generation.
- **IMP-MEM-003** Every guest memory access in either tier must be bounds-checked
  against guest RAM or dispatched to a device. No guest-controlled value may be
  used as a host address without that check (BEH-SEC-001).
- **IMP-MEM-004** Host memory for guest RAM is reserved at creation and
  committed only as the guest touches it. Which parts were ever touched is
  recorded, a mebibyte at a time, so that what reads RAM as a whole (a state
  digest now, a snapshot later) can pass over the rest.
- **IMP-MEM-005** Device registers are accessed only through the slow path. A
  device model must tolerate concurrent access from several harts.
- **IMP-MEM-006** A page enters a TLB only if the whole of it may be accessed
  that way: it lies in RAM, the page tables allow it with the accessed and
  dirty bits already set, and one PMP entry, or none, covers all of it with
  that permission. A page that a PMP boundary divides always takes the slow
  path.
- **IMP-MEM-007** A hart has a TLB for each way an access can be made: from
  U-mode, from S-mode without and with `mstatus.SUM`, and from M-mode. A change
  of privilege mode, of the mode data accesses use (`mstatus.MPRV`), or of SUM
  selects another TLB and flushes nothing. Writing `satp`, a PMP register or
  `mstatus.MXR`, and `sfence.vma`, flush them all.
- **IMP-MEM-008** Instruction fetches have TLBs of their own, one for each
  privilege mode, so that what a hart executes and what it loads and stores
  never push each other out of a TLB.
- **IMP-MEM-009** What the TLBs hold, and so when the page tables are next
  consulted, must not depend on which tier ran, on whether compiled code
  exists, or on whether the trace is on (BEH-DET-001, INT-DBG-005). A page
  whose stores must be noticed, because code was compiled from it or the trace
  logs them, is held in the TLB as writable all the same, marked so that a
  store takes the slow path; the slow path then does what the fast path would
  have, without translating the address again.

As built, translation and protection are in `src/core/mmu.cpp`: the Sv39 walk,
the PMP check, and the slow paths that fill the TLBs. A virtual address becomes
a physical one there, and a physical address becomes a host address only in
`Bus`, which checks it against the memory map. A TLB entry holds the virtual
address of its page as a tag for each kind of access, and what added to a
virtual address in the page gives the host address of that byte. An access is
on the fast path if the tag equals the page of the access's last byte, which
one comparison settles, since an access that runs into the next page cannot
match. Both tiers make that same comparison. The PLIC drives two lines into
each hart, which the hart reads when the machine next evaluates interrupts.

## Trace

- **IMP-TRACE-001** The trace costs nothing while it is off. While it is on the
  machine runs the hart one instruction at a time, and builds each record by
  comparing the hart's registers and traced CSRs before and after, and from a
  log of stores that the hart keeps only while tracing, with its store fast
  path switched off.
  A trace therefore never shows compiled code at work, and the tiers are
  compared by state digest instead
  ([ADR-0006](../adr/0006-tiers-are-compared-by-state-digest.md)).
- **IMP-TRACE-002** Tracing uses the same path through the machine's loop as
  breakpoints do, so that it cannot change what the guest sees (INT-DBG-005).

## JIT

### Regions and entry points

- **IMP-JIT-001** The unit of compilation is a **region**: the guest code
  reachable by direct branches from one **entry point**, within one page and
  within a limit on the number of instructions
  ([ADR-0008](../adr/0008-a-region-stays-in-its-page.md)).
- **IMP-JIT-002** A hart counts how often execution arrives at an address by a
  jump, a call, a return or a trap, at backward-branch targets, and where
  compiled code leaves for an address that has none. An address that passes a
  threshold becomes an entry point and its region is queued for compilation.
- **IMP-JIT-003** A hart continues in the interpreter while a region compiles.
  It must never wait for compilation, except under the `jit-forced` policy.
- **IMP-JIT-004** An indirect jump looks its target up in a table from guest
  address and translation context to compiled entry. On a miss the hart
  continues in the interpreter.
- **IMP-JIT-005** A **landing pad** is a hint only: the JIT may treat one as a
  likely entry point and compile ahead of first use. Correctness must never
  depend on a guest having landing pads
  ([ADR-0005](../adr/0005-zicfilp-as-ratified.md)).
- **IMP-JIT-006** A compiled entry is valid only for the **translation context**
  it was compiled under: the privilege mode, where the page that holds the
  code is in physical memory, and any CSR state the compiled code assumed. A
  region checks all of it each time it is entered. The root page table is not
  part of the context: a region is good for every address space that maps its
  virtual page to the same physical page
  ([ADR-0008](../adr/0008-a-region-stays-in-its-page.md)).
- **IMP-JIT-007** Compiled code consults the software TLBs exactly as the
  interpreter would have (IMP-MEM-009). A region runs only while the fetch TLB
  holds its page, which is when the interpreter would fetch from it without
  its slow path; an instruction the interpreter always takes its slow path to
  fetch, because it reaches the end of its page, is left to the interpreter;
  and a load or store takes the same fast or slow path in either tier.

### Code generation

- **IMP-JIT-010** Guest instructions are lowered to a small intermediate
  representation owned by mym, and optimisations are written against it once.
- **IMP-JIT-011** Machine code is emitted through the assembler library, with
  one backend each for x86-64 and AArch64. x86-64 is implemented first. The
  library is used to assemble and nothing more: which host register holds
  what is decided by mym, on its own intermediate representation
  (IMP-JIT-010), so that the code generated does not change when the
  library's pin moves.
- **IMP-JIT-012** A host with no backend runs the interpreter only. This is a
  supported configuration, not an error, under the `auto` policy.
- **IMP-JIT-013** Floating-point instructions use host FPU instructions, within
  the contract of BEH-FP-001 to BEH-FP-005. The interpreter uses the same host
  operations so that the tiers agree on the same host.
- **IMP-JIT-014** Store-conditional is a host compare-and-swap, and AMOs are host
  atomic instructions, in both tiers.
- **IMP-JIT-015** An instruction the JIT has no code of its own for is executed
  by the interpreter's own code for it, called from compiled code, and never
  by a second implementation (IMP-SEAM-003).

### Runtime

- **IMP-JIT-020** Compilation runs on a pool of background threads sized by the
  machine configuration.
- **IMP-JIT-021** Compiled code counts exactly the instructions it retires, and
  checks the hart's stop point, through which the budget, interrupts that have
  become deliverable and stop requests all reach it (IMP-INT-004), at every
  region entry and every backward branch. A hart therefore leaves compiled
  code within a bounded number of instructions.
- **IMP-JIT-022** An interrupt is taken, and a slice budget expires, at the same
  retired-instruction count in either tier (BEH-DET-001). Where a check inside a
  region finds the budget would be exceeded before the next check, the hart
  finishes the remainder in the interpreter.
- **IMP-JIT-023** Publishing and retiring a compiled entry are atomic with
  respect to running harts. A hart inside a retired region leaves it at its next
  check, and the region's memory is reclaimed only after every hart has done so.
- **IMP-JIT-024** The code cache has a fixed maximum size. When it fills, the
  whole cache is discarded and refilled; individual regions are not evicted.
- **IMP-JIT-025** No mapping of host memory is ever writable and executable
  at the same time, on any host. On macOS the platform JIT memory facility is
  used. Executable memory is mym's own, behind a host interface
  (IMP-GEN-002), not the assembler library's: the code cache is one block of
  a fixed size (IMP-JIT-024), and the library is built without its
  allocator.
- **IMP-JIT-026** A trap raised inside compiled code must present exactly the
  architectural state of the trapping instruction's boundary.

As built, the JIT is `src/core/jit`, and `src/core/tier.cpp` is how a hart
moves between the tiers.

A region is compiled in four steps. The front end (`frontend.cpp`) finds the
instructions reachable from the entry point within the page, cuts them into
blocks at branches and branch targets, and lowers each instruction to the
intermediate representation (`ir.hpp`), whose operands are guest integer
registers and constants. The optimiser (`optimize.cpp`) folds constants
through each block. The register allocator, in the same file, gives host
registers to the guest registers the region uses most, weighting uses inside
loops; they are loaded where the region is entered and written back wherever
it is left. The backend (`backend_x86_64.cpp`) emits position-independent
machine code through asmjit, so a region can be compiled on any thread and
placed in the code cache afterwards. A host with no backend is built with one
that makes nothing (`backend_none.cpp`), so the front end and the optimiser
are built and tested everywhere. AArch64 has no backend yet.

Compiled code does itself what programs spend their time on: integer
arithmetic including M and most of the bit-manipulation extensions, loads and
stores through the TLB, branches, jumps, and floating-point loads, stores,
addition, subtraction, multiplication and division. It calls the
interpreter's floating-point function for the rest of floating point, which
cannot trap once the translation context says floating point is on. Anything
else (a CSR, an atomic, a privileged instruction, a load or store that
misses the TLB) it hands to the interpreter one instruction at a time
(IMP-JIT-015): it writes back the registers it holds, the interpreter
executes the instruction on the hart's state, and compiled code reads its
registers again and goes on, unless the instruction trapped, moved the stop
point to the present, flushed the TLBs, changed the translation context or
retired compiled code, in which case the hart leaves compiled code with its
state already complete (IMP-JIT-026).

Every block begins by comparing the clock, plus the number of instructions in
the block, with the stop point. If the block does not fit, the hart leaves
before it and the interpreter finishes the slice (IMP-JIT-022); so a slice
ends, and an interrupt is taken, on the same instruction in either tier.

The runtime (`jit.cpp`) keeps the code cache, one block of executable memory
from `src/core/host` that is never writable and executable at once; the table
from an address, its translation context and its physical page to compiled
code; and the threads that compile. A hart finds compiled code through its
jump cache, which compiled code also uses for indirect jumps (IMP-JIT-004),
and failing that through the table. A jump out of a region to a known address
goes through a link, a pointer that leads back to the hart until the hart has
found the target's compiled code and from then on straight to it.

The harts of a machine share one runtime, and so the code each of them has
had compiled. Its tables are under one lock, which a hart takes to look a
region up when its jump cache does not have it, to publish, to resolve a link
and to retire. A link is one word, written whole, so a hart running through
it sees where it led before or where it leads now. A region that is retired
is taken out of the table and its links turned back, and its code is left
where it is, since harts may be in it; they are made to return to the
machine, and there find it gone (IMP-JIT-023). Two things wait for every hart
instead, which the machine arranges when a hart next returns to it
(IMP-THR-007): a page is compiled from only once no hart can still store to
it unnoticed, and the cache is discarded only once no hart is inside it.
With one hart neither waits.

So that a region can be published while harts run the code beside it, the
code cache is mapped twice where the host allows, once to run from and once
to write through, which is so on Linux; macOS's JIT memory is writable per
thread. Elsewhere, what is published at one time starts on a host page of its
own, since writing to a page takes it from whoever is running it
(IMP-JIT-025).

Under `auto` a region is compiled once execution has arrived at its entry
point 64 times, which on the Linux boot is the threshold that costs least.
Under `jit-forced` every address a hart reaches without compiled code is
compiled there and then, and the interpreter runs only what cannot be
compiled and what is left of a slice too short for the next block.

### Invalidation

- **IMP-INV-001** Compiled code and decoded-instruction caches are invalidated
  by detecting writes to physical pages that hold their source instructions.
  Such pages are write-protected in every hart's software TLB, and a write takes
  the slow path, which retires the affected entries before the store completes.
- **IMP-INV-002** Invalidation must not depend on the guest executing `fence.i`.
  Stale code must never execute after the write that changed it becomes visible
  to the writing hart. Another hart that is running the code leaves it within
  a bounded number of instructions, with no fence of its own.
- **IMP-INV-003** Writes through the debugging interface, image loading and
  snapshot restore invalidate in the same way.
- **IMP-INV-004** A change of translation context selects a different set of
  compiled entries (IMP-JIT-006) and need not discard any.

As built, the runtime records, for each page of RAM that compiled code was
made from, which of its bytes the code was made from. Stores to such a page
take the slow path (IMP-MEM-009), which retires every region of the page if
the store touches one of those bytes, or if a region is still being compiled
from the page; a store elsewhere in the page, to data that shares it with
code, retires nothing. Retiring a region takes it out of the table, turns the
links that led to it back to the hart, and makes every hart forget its jump
cache and leave compiled code; the region's memory is reclaimed when the
cache is next discarded. Whoever stores to such a page holds the runtime's
lock from the check until the store is done, so that no region is made from
the page in between, from bytes that are about to change. A page whose code is retired again and again is one
the guest keeps writing its code in, and under `auto` is left to the
interpreter. A machine reset discards the whole cache.

## Threads and slices

- **IMP-THR-001** Each hart runs on its own host thread for the duration of a
  slice ([ADR-0003](../adr/0003-harts-run-on-parallel-host-threads.md)). A
  one-hart machine may run its hart on the calling thread.
- **IMP-THR-002** A slice starts by giving every hart its budget and releasing
  the hart threads, and ends when every hart has stopped at an instruction
  boundary. The caller's thread does nothing else in between.
- **IMP-THR-003** An early stop (breakpoint, power-off, reset, stop request,
  fatal error) sets a flag every hart observes at its next check, and the slice's
  remaining time is returned to the caller unused.
- **IMP-THR-004** Frontend input is applied to device models only between
  slices, on the caller's thread.
- **IMP-THR-005** A hart in WFI blocks its host thread until an interrupt for it
  becomes pending or the slice ends. It must not spin.
- **IMP-THR-006** State shared between harts (RAM, device models, the PLIC, the
  code cache tables) must be safe under concurrent access. Per-hart state is
  touched only by that hart's thread during a slice.
- **IMP-THR-007** What one hart needs of another, it posts to it: a set of
  requests that the other hart acts on itself, at its next instruction
  boundary. A hart that must know the other has acted waits for it, and does
  so only between instructions and outside compiled code, where it is itself
  ready to act on whatever is posted to it; so two harts never wait for each
  other. A hart that is not executing, because its part of the slice is done
  or it sleeps or it waits like this, counts as having acted: it acts before
  it executes anything more.
- **IMP-THR-008** Whatever is posted to a hart that has finished its part of
  a slice is done on the caller's thread when the slice ends, so that between
  slices a machine's state is all in its harts, memory and devices
  (BEH-TIME-007, INT-SNAP-001).
- **IMP-THR-009** A hart that waits follows the clocks of the harts that run
  (BEH-TIME-005). While one waits, the others return to the machine every
  few tens of thousands of instructions, which costs nothing when none does.

As built, the harts of a machine of several each have a thread, started at
the machine's first slice and kept until it is destroyed (INT-C-003); a
machine of one hart has none, and neither does a step, which runs its hart on
the caller's thread. The loop that runs a hart is `Machine::run_hart`, the
same in each case. A slice is given to the threads under one mutex, which
also guards what the harts wait on one another for, and the caller waits for
them on it.

The requests that are posted (`post` in `src/core/hart.hpp`) are an end to
the slice, a look at the hart's interrupt lines, the SBI's IPI and start, and
three that the poster waits for: a remote fence, giving up direct stores to
pages that have become protected, and leaving compiled code. Posting is a
set bit and the hart's stop point moved to the present, which is how
everything else already reaches a hart (IMP-INT-004); a hart that sleeps is
also woken. `Machine::bring_together` is the wait.

A hart that executes WFI, and that no timer of its own will wake before the
slice ends, sleeps on that mutex until something is posted to it
(IMP-THR-005). One whose timer will wake it sleeps too, until every hart that
still runs has brought its clock to the deadline: only then can nothing they
do wake it earlier. When all the harts sleep, the one with the earliest
deadline goes on. The harts' clocks therefore stay together while any of
them is idle, which is what a kernel that reads the time on one hart and
acts on it on another needs; two harts that both run are brought level only
by the end of the slice ([ADR-0003](../adr/0003-harts-run-on-parallel-host-threads.md)).

## Virtio and disks

Built. The decisions are in
[ADR-0010](../adr/0010-a-disk-is-a-raw-file-and-a-delta.md) and
[ADR-0011](../adr/0011-a-disk-completes-a-request-at-the-notification.md).

- **IMP-VIO-001** The virtio-mmio transport is written once, for every virtio
  device: the registers, the negotiation, the queues and the walking of
  descriptor chains. A device model is handed a request as buffers that have
  been checked, and never reads a queue or follows a guest address itself.
- **IMP-VIO-002** Every address a driver gives (of a queue's three parts, of
  a buffer) is checked against the memory map, as wholly RAM, before it
  becomes a host address, and checked again each time it is used, since a
  queue's memory is the guest's to change. The walk of a chain is bounded by
  the size of the queue, so that it ends whatever the chain says
  (BEH-DEV-072).
- **IMP-VIO-003** What a device writes to guest RAM (the data of a read, the
  status of a request, the used ring) is a write other than a hart's own
  store: it calls `Hart::note_write` first and keeps what that returns until
  the write is done (IMP-INV-003).
- **IMP-VIO-004** A device is driven by whichever hart stores to its
  registers, under a lock of the device's own, which is held for the whole
  of a request (BEH-DEV-065). A hart never waits for another hart while it
  holds one (IMP-THR-007).
- **IMP-DISK-001** A disk file is reached through a small interface in
  `src/core/host` (open, size, read at an offset, write at an offset, make
  durable, close), one implementation per host (IMP-GEN-002). Reads and
  writes name their offset: a file has no position that two harts could
  share.
- **IMP-DISK-002** A delta is a map from the number of a 4 KiB block to its
  contents. A block enters it whole, filled from the disk file where the
  guest wrote only part of it, and memory is taken for a block when it is
  written, never for the capacity ahead of need (BEH-DEV-064).
- **IMP-DISK-003** A commit writes the delta's blocks to the file in rising
  order, has the host make the file durable, and only then empties the
  delta (BEH-DEV-066).
- **IMP-DISK-004** A disk's section of a snapshot holds the transport's and
  the queue's state, what INT-SNAP-006 lists, and the delta's blocks in
  rising order. `load` refuses a block outside the disk, one out of order or
  twice, and more blocks than the capacity allows (IMP-SNAP-004).
- **IMP-DISK-005** The state digest of a machine, when it is asked to cover
  RAM, covers each delta too, as block numbers and contents in rising order,
  so that tiers, hosts and runs are compared on what they wrote to a disk. It does not cover the disk files,
  which are inputs, as images are.
- **IMP-DISK-006** SHA-256, for the digest of a disk file, is implemented in
  `mymcore`: it is small, and the core takes on no library for it.

As built, the transport is `VirtioMmio` in `src/core/devices/virtio.cpp`, a
device of the bus like any other, and the machine has eight of them, one for
each slot, whether or not anything is in it. What is in a slot is a
`VirtioModel`: it says what it is and what it offers, and is handed each
request as two lists of buffers, those to read and those to write
(IMP-VIO-001). A driver's notification is a store to a register, so a
request is carried out on the path of that store: `VirtioMmio::notify` finds
the three parts of the queue in RAM, takes each chain the driver made
available, announces every buffer the device may write
(`Hart::note_write`, with one hold for the whole notification), has the
model carry the request out, and puts it in the used ring. Compiled code
leaves a store to a device to the interpreter, so nothing of this is the
JIT's. The device counts for itself how far it has come in both rings; it
never takes the guest's word for what it has used.

`Disk` in `src/core/devices/disk.cpp` is the one model. Its file is a
`host::File` (`src/core/host/file.hpp`). Its delta is a map, ordered by
block number, of blocks of 4 KiB: a read takes each block from the delta if
it is there and from the file if not, and a write first makes sure that it
can happen whole (that the capacity allows the blocks it adds, and that the
host can supply what the file holds of a block written only in part) and
only then changes anything. `Disk::commit` is the one place a disk file is
written. A host that fails a read makes the
model say so; the transport then sets a flag of the machine's and ends the
hart's burst, and `Machine::run_hart` ends the slice with the host error
(BEH-DEV-067), as it ends one for the power device.

In a snapshot the configuration's section says how many disks there are,
and of each whether it is read-only and what its capacity is; a `VIRT`
section for each occupied slot, after the power device's, holds the
transport's registers and queues and then what the device adds, which for a
disk is its size, the SHA-256 of its file (`src/core/sha256.cpp`) and the
blocks of its delta. `Machine::restore` is told the files in the
configuration it is given for the host's choices, makes the machine with
them, and each disk then checks its own file against its section.

## Container runs

Built. The decision is in
[ADR-0012](../adr/0012-a-container-image-is-flattened-into-a-disk.md).

- **IMP-CTR-001** Reading a container image and writing a root disk is code
  of the command line, in `src/cli/container`, and depends on nothing of
  `mymcore`. It invokes no program of the host. Its readers of tar and of
  JSON and its EROFS writer are mym's own; decompression is the libraries'
  (IMP-GEN-004).
- **IMP-CTR-002** A container image is untrusted. Every length and count read
  from a layout, a manifest, an archive or a compressed stream is checked
  before it is used as a size, and names are made into paths within the
  image's root, with `..` and absolute names refused, before anything is
  done with them. `mymtest` compiles these sources in, as it does the
  control protocol's, and a fuzzing target reads archives (INT-CTR-004).
- **IMP-CTR-003** Nothing of the host goes into a root disk: no time, no
  name, no identifier that is not derived from the image, and files are laid
  out in an order the image alone decides (INT-CTR-003).
- **IMP-CTR-005** The layers are read twice and never held: once for what
  each entry is, from which the tree of the image is made and the place of
  everything in the root disk decided, and once for the bytes of the files
  that are left, which go straight from the layer to their place. Memory is
  taken for what the files are, not for what they hold, and nothing is
  written to the host but the root disk, under another name until it is
  whole (INT-CTR-004).
- **IMP-CTR-004** The init is a guest program in this repository, in C with
  no C library, with the kernel configuration for container runs and the
  script that builds the kernel and the initramfs beside it, in
  `guest/container`. It is built by the RISC-V Clang the guest tests use
  (VER-CI-001). Building `mym` needs none of it.

As built, `mymcontainer` is these, each a file or two of
`src/cli/container`:

- `source`: streams of bytes, of a file or a part of one, and of what a gzip
  or a zstd stream holds, told apart by how they begin.
- `json`, `tar`: the readers. The tar reader has ustar, the pax records for
  long names, large sizes, owners, times and extended attributes, and GNU's
  long names and binary numbers. A sparse file it refuses.
- `layout`: the files of an image layout, in a directory or found once in a
  tar archive, and the search of its index for the image for
  `linux/riscv64`. A descriptor that does not say what machine its image is
  for is looked into; the configuration says. Every blob read is checked
  against the SHA-256 it is named by (`src/common/sha256.cpp`, which the
  core is built with too), the layers as they stream past.
- `tree`: the image as one tree of what its files are. A layer's whiteouts
  are applied before its entries, wherever in it they stand, so that they
  take away only what the layers below left. A file of several names is one
  node under each.
- `erofs`: the writer. Every inode is of the extended form, so that each has
  its own time and a 32-bit owner, and of the plain layout: its data is
  whole blocks, in a row. Nothing is compressed, put inline or shared. That
  costs a block for a file of one byte, and makes a layout that is the same
  every time and that there is little to get wrong in. The inodes follow
  the superblock, as `mkfs.erofs` puts them, so that none is numbered 0.
  An extended attribute whose name EROFS has no prefix for is left out.
- `flatten`: the two passes of IMP-CTR-005. A root disk of more than 64 GiB
  is refused, so that an image cannot fill the host's disk by what it claims
  to hold.

`mym image flatten` is `src/cli/image.cpp`.

A container run is made ready in `src/cli/container_run.cpp`, before there
is a machine: the image is found, what the init is to run is settled from
the image's configuration and the command line and refused if it cannot be,
the kernel and the initramfs are found (`src/cli/host_paths.cpp` knows where
a host keeps things), the settings are appended to the initramfs as a cpio
archive of one file, and the root disk is taken from the cache or made. What
comes of that is the options of an ordinary kernel boot with ordinary disks,
the root read-only and each volume to be committed, and from there on
`mym run` does what it does for any machine. It holds the command's input
back until the init's word that it is ready has come through the console.

The guest's side is `guest/container`: `init.c` and the one header it is
built with, the kernel's configuration, and `build.py`, which builds the
kernel as the boot test's is built (it uses that test's script for the pins
and the build) and compiles the init with the same Clang into an initramfs
that holds nothing else. The kernel has no initramfs of its own.

## Machine process

- **IMP-PROC-001** The machine process opens no file, socket or other host
  resource on the guest's behalf, other than the configured disk files,
  opened when the machine is created or restored.
- **IMP-PROC-002** After start-up the machine process needs only its pipes, its
  shared memory, its open disk files, threads, and the ability to map
  executable memory. Nothing in the design may add to this list without
  revising this requirement.
- **IMP-PROC-003** Reducing the process's host privileges to that list, using
  each host's own mechanism, is implemented in a later milestone, in
  host-specific code.
- **IMP-PROC-004** The machine process must not depend on the frontend's working
  directory, environment or locale.
- **IMP-PROC-005** The machine process reads standard input on a thread of its
  own and carries out requests on the main thread, in order. The reading
  thread applies a stop request the moment it arrives, so that it can end a
  slice in progress, and notices the end of input at once. The control
  protocol's codec and request handling are in `src/cli` and depend only on
  `mym.h` (INT-GEN-002).

## Snapshots

- **IMP-SNAP-001** The snapshot format is a versioned sequence of tagged
  sections with explicit sizes and fixed little-endian layouts, so a reader can
  reject what it does not understand.
- **IMP-SNAP-002** RAM pages that were never touched are not stored.
- **IMP-SNAP-003** Every device model defines its own section, and a snapshot is
  taken only between slices.
- **IMP-SNAP-004** What a snapshot holds of a hart or a device is checked as
  it is read, by the hart or the device itself, against what it could hold:
  a register against the values a write of it can leave, an address against
  the memory map. Nothing read is used first and checked afterwards
  (INT-SNAP-004).
- **IMP-SNAP-005** A hart's software TLBs are in its section, as virtual and
  physical pages. What they hold decides when the page tables are next
  consulted (IMP-MEM-009), which a guest that changes its tables without a
  fence can see, so a machine restored without them would not go on as the
  original (INT-SNAP-003).

As built, the format is in `src/core/snapshot.hpp`: a header that names the
format's version and the mym that wrote it, then sections, each a tag, a size
and fields of fixed widths: the configuration, the machine's own state and
its images, one for each hart, one for each device that has state (the PLIC,
the UART, the power device and each virtio-mmio slot that holds a device;
the CLINT's is in the harts), one for each run of RAM that holds anything,
and an end. They come in that order and a reader
takes them in it: a section it does not expect, one longer or shorter than
its fields, or anything after the end is refused. The format's version
changes whenever a section's layout does, and a reader refuses any version
but its own (INT-SNAP-002).

Each part writes and reads its own section: `Hart::save` and `Hart::load`,
the same two of each device, `Bus::save_ram` and `Bus::load_ram`, and
`Machine::snapshot` and `Machine::restore` in `src/core/snapshot.cpp`, which
put them in order. Restoring makes a machine from the configuration, as
creating one does, and then loads the rest into it. RAM is written a run of
pages at a time; a chunk that was never touched is passed over unread
(IMP-MEM-004), and a page of zeroes is left out wherever it is.

A snapshot needs nothing of what the harts ask of one another, because
nothing is on its way between slices (IMP-THR-008), and nothing of the JIT,
which a restored machine fills again as it runs.

## Milestones

Each milestone ends with its verification pillars passing on all supported
hosts.

Status: milestones 1, 2 and 3 are implemented, except that milestone 3 has no
AArch64 backend yet: on an AArch64 host the interpreter runs everything
(IMP-JIT-012). Milestone 4 is implemented. Milestone 5 is begun: its disks
are built ([Disks and container runs](#disks-and-container-runs)), and the
rest of it is not started. Running a container image, which belongs to no
milestone, is implemented on them.
Kernel boot, which belongs to no milestone, is implemented.

1. **Interpreter, M-mode.** One hart. RV64GC, the bit-manipulation extensions
   and Zicfilp. RAM, CLINT, UART, power and reset. ELF loading, the C API for
   lifecycle, running, UART and inspection, and `mym run`. Upstream ISA suites
   and differential tests pass.
2. **Privileged machine.** S and U modes, Sv39, PMP, PLIC, the remaining
   extensions of BEH-ISA-002, the trace stream, the control protocol and
   `mym serve`. The test kernel passes, and stock OpenSBI with a stock Linux
   kernel boots to a shell from an initramfs, on the interpreter.
3. **JIT.** x86-64 backend, then AArch64, with tier-equivalence testing and
   fuzzing. Benchmarks establish the performance baseline.
4. **Several harts and snapshots.** Several harts on parallel threads, with
   the SBI extensions a kernel built for them needs, and snapshots.
5. **Devices.** What a machine needs to boot Linux to a graphical desktop:
   the framebuffer, the input device and the disks, which `behaviour.md`
   specifies, and networking, audio, a real-time clock and a
   source of entropy, which it does not yet. The milestone starts by
   specifying those four, and whatever else the desktop turns out to need.
   Each takes what it needs from the frontend, never from the host
   (BEH-DET-003). Snapshots come first so that each device defines its
   section as it is added (IMP-SNAP-003). A stock Linux distribution boots to
   a desktop that is drawn, takes input, keeps files and reaches a network.

### Before milestone 3

Milestone 3 starts from an interpreter the JIT can be built beside and
measured against. These come first, each as a change to the interpreter alone
that passes milestone 2's pillars on every host:

1. A trial that the assembler library builds and runs on every supported host
   under mym's warning flags, used as an assembler only. It did, and was
   removed; ADR-0007 has what it found.
2. The benchmark programs and their runner (VER-PERF-001), so that what follows
   is measured against a baseline.
3. The hart state both tiers share, in a structure of its own with a layout
   the compiler checks (IMP-SEAM-001).
4. An instruction decoder that both tiers consume (IMP-SEAM-003). It may cost
   the interpreter at most 5% on the benchmarks. A cache of decoded
   instructions (IMP-INT-003) waits for milestone 3, which builds the
   invalidation it needs.
5. State digests, by which the tiers are compared, and a choice of tier policy
   in the guest test harness (VER-TIER-001, VER-SUITE-005).
6. Fuzzing targets for the parts that need no JIT: the instruction decoder, the
   ELF loader and the control-protocol decoder (VER-FUZZ-001).
7. The decision on the assembler library, recorded in `docs/adr`.

### Kernel boot

Kernel boot ([ADR-0008](../adr/0008-kernel-boot-with-a-built-in-sbi.md)) is
not part of a milestone. It was built beside milestone 3, on a branch of its
own, because it meets the JIT's work in one place only: the `ecall` case of
the interpreter's slow path.

The work, in the order it was done, each step with its requirements and tests:

1. The initrd and the command line: kept by the machine, written into the
   device tree, which is now built again whenever either changes, and given
   through the C API, the control protocol and `mym run`. They work in
   firmware boot too.
2. Kernel boot in the core: reading the header of a kernel, the layout of RAM,
   the state a hart starts a kernel in, the SBI and its extensions, and the
   fatal error for a trap that would reach M-mode.
3. Loading a kernel through the C API, the control protocol and `mym run`.
4. The Linux boot test with no firmware, in CI beside the one with OpenSBI,
   and the documentation of how to boot Linux.

All four are done. The guest tests and the benchmarks do not see kernel boot:
the first are firmware boots compared with a simulator that has no such SBI,
and the loop the second measure is unchanged. It did move, though, and ran a
fifth slower for it, until its function was given a fixed alignment
(`src/core/host/placement.hpp`): the benchmarks are to be run after a change
to the core even when the loop is not touched.

Where it met the JIT, three things were settled that neither side's tests
could see alone:

- Compiled code leaves an `ecall` to `Hart::execute_slow`, as it does any
  instruction that can trap, so the SBI is entered from one place for both
  tiers (BEH-DET-001).
- The debug console's read, the one place the SBI writes guest RAM, calls
  `Hart::note_write` first, so that code compiled from that memory is retired
  (IMP-INV-003).
- The scheduled run compares the state digests of a kernel boot of Linux
  between tier policies and between hosts (VER-TIER-001, VER-DET-001).

The SBI extensions that several harts need, IPI, remote fence and hart state
management, came with the harts in milestone 4.

Left for later:

- A registered SBI implementation ID.

Not in scope: a kernel or firmware shipped with mym; compressed, ELF or EFI
kernels; booting through OpenSBI's `fw_payload` or `fw_dynamic`; and SBI
extensions that Linux does not need on this machine.

### Disks and container runs

The disks are the first piece of milestone 5: the virtio-mmio transport
they bring is what every later virtio device stands on. Running a container
image is built on them and belongs to no milestone, as kernel boot belonged
to none. [`docs/design/disks-and-containers.md`](../design/disks-and-containers.md)
records what was decided and why.

The work, in order, each step with its requirements and tests:

1. The specification and the decision records (ADR-0010, ADR-0011,
   ADR-0012). Done.
2. The virtio-mmio transport and the disk, read-only, with a fuzzing target
   for the queue. Done.
3. The delta and writes, the disks of the configuration, the snapshot
   sections and the restore that names the files again, and the commit, in
   the C API and the control protocol. Done. The snapshot format is version
   2 and the control protocol version 2.
4. `mym run --disk`, and the Linux boot test mounting a disk and writing to
   it. Done: stock Linux's own driver finds the disk and keeps an ext4 file
   system on it.
5. The reader of container images and the EROFS writer, `mym image flatten`,
   and their fuzzing target. Done.
6. The init, the kernel configuration for container runs, and the script
   that builds them. Done.
7. `mym run --container`, with volumes and the cache, and the container
   test. Done: stock Linux mounts the root disks mym writes.

Left for later: discard, so that a delta can shrink; a released `mym` that
carries a kernel and an initramfs; a volume the init formats when it is
empty; a scratch disk as the upper layer of a container's root; standard
error apart from standard output; pruning the cache; and a network for a
container, which waits for milestone 5 to specify one.

Not in scope: disk file formats other than raw (VHD, VHDX, qcow2), which
their own tools convert; fetching a container image from a registry; a
container runtime in the guest; and a device that shares a host directory
with the guest.

After the milestones, in no fixed order: the GDB stub (possible any time after
milestone 2), process sandboxing, a GPU-backed display, and the later
extensions listed in `behaviour.md`.
