# Behaviour

What a mym machine does, as seen by the guest and by the frontend. Terms in
**bold** on first use are defined in [`GLOSSARY.md`](../../GLOSSARY.md).

## Conventions

- Every requirement has a stable identifier such as `BEH-TIME-002`. Identifiers
  are never reused or renumbered; a withdrawn requirement keeps its number and
  is marked withdrawn.
- "Must" marks a requirement. Everything else is explanation.
- The RISC-V specifications are referenced, not restated. Unless a requirement
  here says otherwise, the machine behaves as the *RISC-V Instruction Set
  Manual*, Volume I (Unprivileged) and Volume II (Privileged), specify for the
  extension versions ratified as of December 2026. This document records only
  the choices those specifications leave open, and the places mym deviates.
- Tests cite the identifier they check. See [`verification.md`](verification.md).

## Priorities

mym is a RISC-V machine that runs inside a video game, for educational and
recreational use. Performance comes before strict hardware fidelity. Where the
two conflict, mym keeps what compiled guest software depends on and gives up
the rest, and each such case is listed under [Deviations](#deviations).

## Instruction set

- **BEH-ISA-001** The machine must implement RV64 only. `misa.MXL`, `SXL` and
  `UXL` are read-only and indicate 64 bits.
- **BEH-ISA-002** The machine must implement these unprivileged extensions:

  | Group | Extensions |
  |---|---|
  | Base | RV64I, M, A, F, D, C, Zicsr, Zifencei |
  | Counters | Zicntr, Zihpm |
  | Bit manipulation | Zba, Zbb, Zbs, Zbc |
  | Scalar cryptography | Zbkb, Zbkc, Zbkx, Zknd, Zkne, Zknh |
  | Floating point | Zfa, Zfhmin |
  | Code size | Zcb |
  | Control flow | Zicond, Zicfilp |
  | Cache blocks | Zicbom, Zicbop, Zicboz |
  | Hints and waits | Zawrs, Zihintpause, Zihintntl |
  | May-be-operations | Zimop, Zcmop |

- **BEH-ISA-003** The machine must implement the M, S and U privilege modes,
  Sv39 paging, PMP, and Sstc.
- **BEH-ISA-004** Every encoding that is reserved, or belongs to an extension
  the machine does not implement, must raise an illegal-instruction exception.
- **BEH-ISA-005** The extension set is fixed. It must not vary with machine
  configuration: there is one mym machine.
- **BEH-ISA-006** Zicfilp must behave as ratified. The landing-pad enable bits
  are writable and are clear at reset.

Planned for later and not part of this specification: V, H, Sv48, Zicfiss, Zkr.
Zkr needs a design for its entropy source that does not break
[determinism](#determinism).

## Implementation-defined choices

- **BEH-ARCH-001** Misaligned loads and stores must succeed without a trap.
  The machine reports this as Zicclsm.
- **BEH-ARCH-002** The machine is little-endian only. `mstatus.MBE`, `SBE` and
  `UBE` must read as zero and ignore writes.
- **BEH-ARCH-003** `cycle` and `instret` must both equal the hart's count of
  **retired instructions**. Zihpm event counters must read as zero.
- **BEH-ARCH-004** The machine must not update page-table accessed and dirty
  bits. An access that needs a bit set raises a page fault (Svade behaviour).
- **BEH-ARCH-005** Address-space identifiers are not implemented. `satp.ASID`
  must read as zero.
- **BEH-ARCH-006** RISC-V debug mode and debug triggers are not implemented.
  `tselect` and `tdata1` to `tdata3` read as zero and ignore writes, which
  tells a guest there are no triggers. A guest `ebreak` must trap to the guest
  as an ordinary breakpoint exception.
- **BEH-ARCH-007** Guest traps, including illegal instructions and faults taken
  inside trap handlers, must be delivered to the guest as specified. They never
  stop the machine by themselves.
- **BEH-ARCH-008** There are 16 PMP entries with a granularity of four bytes,
  supporting the top-of-range, four-byte and power-of-two address modes and
  the lock bit. The registers of the other 48 entries exist and read as zero.
  A configuration written with write permission and without read permission
  has its write permission cleared.
- **BEH-ARCH-009** `satp` accepts the Bare and Sv39 modes. A write that asks
  for any other mode must leave the register unchanged.
- **BEH-ARCH-010** Every exception the machine can raise, other than an
  environment call from M-mode, can be delegated to S-mode, and so can the
  three supervisor interrupts. Nothing else can.
- **BEH-ARCH-011** WFI is an illegal instruction in U-mode, and in S-mode while
  `mstatus.TW` is set. Otherwise it waits until an interrupt is pending and
  enabled in `mie`, whether or not that interrupt can be taken.
- **BEH-ARCH-012** The cache-block instructions work on blocks of 64 bytes.
  The machine has no cache: `cbo.zero` zeroes its block, and the management
  instructions only check that they are permitted and that the block is
  readable RAM, reporting a failure as a store fault.
- **BEH-ARCH-013** A load or store that crosses a page boundary and faults in
  the second page must store nothing in the first, and must report the address
  of the first byte of the second page. A page-table entry that lies outside
  RAM, or that PMP denies to S-mode, raises an access fault for the kind of
  access being made.
- **BEH-ARCH-014** Atomic instructions, instruction fetches and page tables
  need RAM: on a device's memory they raise an access fault.

## Floating point

Guest floating point executes on the host FPU
([ADR-0002](../adr/0002-floating-point-uses-host-arithmetic.md)).

- **BEH-FP-001** Under round-to-nearest-even, add, subtract, multiply, divide,
  square root and conversions must give IEEE 754 correct results.
- **BEH-FP-002** Float-to-integer conversions must honour their static rounding
  mode and must give the results RISC-V specifies for out-of-range and NaN
  inputs.
- **BEH-FP-003** NaN-boxing of narrower values in 64-bit registers, comparisons,
  sign injection, classify and moves must be exact.
- **BEH-FP-004** `frm` and `fflags` must be readable and writable, and must hold
  the value last written by the guest until an instruction updates them.
- **BEH-FP-005** The following are best effort and guests must not rely on them:
  the dynamic rounding mode in `frm`; static rounding modes other than
  round-to-nearest-even on arithmetic; accrued exception flags in `fflags`; NaN
  payloads and canonicalisation; single-rounding fused multiply-add on a host
  without it.

## Atomics and memory ordering

- **BEH-ATOM-001** AMO instructions must be atomic with respect to every other
  hart.
- **BEH-ATOM-002** A store-conditional must succeed only if the addressed
  memory holds the value the paired load-reserved read, and the store must be
  atomic with that comparison
  ([ADR-0004](../adr/0004-lr-sc-emulated-with-compare-and-swap.md)).
- **BEH-ATOM-003** A store-conditional with no valid reservation, or to an
  address other than the reserved one, must fail. A trap or a second
  load-reserved must clear the reservation.
- **BEH-ATOM-004** Ordinary loads and stores must provide a memory model at
  least as strong as RVWMO. The machine does not claim Ztso.

## Determinism

- **BEH-DET-001** Which **tier** executed an instruction must never be visible
  to the guest or change any machine state the guest or frontend can observe.
- **BEH-DET-002** A machine with one hart must be deterministic: the same
  configuration, images, **disk files** and sequence of frontend operations
  must produce the same machine state at every slice boundary, on every host. The floating-point
  items in BEH-FP-005 are excluded, and for those the guarantee holds only
  between hosts of the same architecture.
- **BEH-DET-003** The machine must never read the host clock, host entropy, or
  any other host state that varies between runs, on the guest's behalf.
- **BEH-DET-004** In a machine with several harts, each hart must be
  deterministic given the values it reads from memory and the interrupts it
  receives. The interleaving between harts is unspecified
  ([ADR-0003](../adr/0003-harts-run-on-parallel-host-threads.md)).

## Time

- **BEH-TIME-001** Guest time must advance only as a function of retired
  instructions and frontend requests, never host time.
- **BEH-TIME-002** The guest timer has a nominal frequency of 10 MHz, reported
  in the device tree. One tick passes per *R* retired instructions, where *R* is
  set at machine creation and defaults to 100.
- **BEH-TIME-003** Guest time advances in **slices**. For a slice of *T* ticks
  every hart receives a budget of *T × R* retired instructions.
- **BEH-TIME-004** Within a slice, a hart must read the time as the slice's
  start time plus its own retired instructions in the slice divided by *R*. A
  hart's timer interrupt therefore becomes pending at a fixed retired-instruction
  count on that hart.
- **BEH-TIME-005** A hart waiting in WFI consumes its budget without retiring
  instructions: its time jumps to its next timer deadline or to the end of the
  slice, whichever comes first. Among several harts it makes that jump once
  no hart that is still running is behind the time it jumps to, so that
  nothing they do could have ended its wait earlier; and where another hart
  does end its wait, its time has meanwhile come to about that hart's.
- **BEH-TIME-006** Frontend input and external interrupts caused by it must
  take effect only at a slice boundary.
- **BEH-TIME-007** An inter-hart software interrupt becomes pending on the
  target hart at an unspecified point no later than the end of the slice in
  which it was raised. The same holds of whatever else one hart asks of
  another: between slices nothing is left on its way.
- **BEH-TIME-008** A trap consumes the guest time of one retired instruction
  without retiring one. Guest time therefore advances whatever the guest does,
  and a guest that only ever traps still uses up its slice (BEH-SEC-002).

## Slices and stopping

- **BEH-RUN-001** A slice must end with exactly one **stop reason**:

  | Stop reason | Meaning |
  |---|---|
  | Budget exhausted | Every hart used its budget. |
  | Idle | Every hart is in WFI, or stopped (BEH-SBI-010), and none has a timer deadline pending. |
  | Breakpoint | A hart reached a frontend breakpoint or finished a single step. |
  | Power-off | The guest requested power-off; carries the guest's exit code. |
  | Reset | The guest requested a reset. |
  | Stop requested | The frontend asked the slice to end early. |
  | Fatal error | The machine cannot continue. This is a mym defect, never a guest error. |
  | Host error | The host failed the machine: a disk file could not be read (BEH-DEV-067). Neither a mym defect nor a guest error. |
  | Trace full | The instruction trace is on and has reached its limit of unread records. |

  A slice that ends idle has still advanced guest time by its full length
  (BEH-TIME-005). The stop reason tells the frontend that further slices are
  pointless until it has input to supply.

  Where the harts of a slice stop for different reasons, the slice's is the
  first of theirs in this order: fatal error, host error, power-off, reset,
  breakpoint,
  trace full, stop requested, budget exhausted, idle.

- **BEH-RUN-002** When a slice ends early, every hart must be stopped at an
  instruction boundary, and the slice's unused time must not have passed.
  The harts stop where each of them is, which is not at one time: the
  machine's time is then that of the hart that came furthest, and in the next
  slice the others run until they are level with it.
- **BEH-RUN-003** After power-off, a fatal error or a host error the machine
  must refuse to run further slices. After a reset stop reason the machine is in its reset
  state with its images reloaded.

## Reset and boot

A machine boots in one of two ways
([ADR-0008](../adr/0008-kernel-boot-with-a-built-in-sbi.md)). In a **firmware
boot**, which is what a machine does unless it is given a kernel, the guest
supplies everything that runs. In a **kernel boot** mym starts a kernel itself
and is the SBI it calls.

- **BEH-BOOT-001** The frontend supplies one or more **images** before the
  first slice: ELF files, or raw bytes at a stated address. The entry point is
  the entry of the first ELF image unless the frontend states one. A
  position-independent ELF executable is loaded at the addresses it states and
  is not relocated; firmware built that way relocates itself.
- **BEH-BOOT-002** At reset in a firmware boot every hart must be in M-mode
  with its program counter at the entry point, `a0` holding its hart id, and
  `a1` holding the address of a flattened device tree. Other registers and
  CSRs hold their specified reset values, or zero where the specification
  leaves them open.
- **BEH-BOOT-003** The device tree must be generated by mym from the machine's
  configuration and must describe every device present, the memory size, the
  hart count, the timer frequency and the ISA string. Its `/chosen` node
  carries the command line (`bootargs`) and the place of the initrd
  (`linux,initrd-start`, `linux,initrd-end`) when the frontend supplied them,
  and mym adds no command line of its own. It is placed in the last pages of
  RAM, and an image that would overlap it is refused.
- **BEH-BOOT-004** mym contains no firmware. Everything that runs in a machine
  is a guest-supplied image, and in a firmware boot there is no SBI but the
  guest's own. In a kernel boot mym is the SBI (BEH-SBI), on the host: it puts
  nothing in the machine's memory but the device tree.
- **BEH-BOOT-005** Stock OpenSBI and a stock Linux kernel, configured and built
  for mym's device tree with no source patches, must boot to a shell.
- **BEH-BOOT-006** The frontend may supply an **initrd** and a command line,
  for a guest that reads them from the device tree. mym chooses where the
  initrd goes: the pages directly below the device tree, starting on a page
  boundary. An image that would overlap it is refused, and so is an initrd or
  a command line that would put it, or the device tree, on an image already
  loaded.
- **BEH-BOOT-007** A machine is in a kernel boot once the frontend has loaded
  a **kernel**: a flat, little-endian RISC-V boot image, known by its header.
  mym places it at the offset from the start of RAM that its header states.
  The memory the header says the kernel occupies, which is more than the
  file, is kept clear of every other image and of the initrd. What has no such
  header, or does not fit, is refused. A kernel boot has no ELF image and no
  stated entry point: either is refused where there is a kernel, and a kernel
  where there is either. Raw images may accompany a kernel.
- **BEH-BOOT-008** At reset in a kernel boot hart 0 must be at the first
  instruction of the kernel in S-mode, with `a0` holding its hart id, `a1` the
  address of the device tree, `satp` zero and interrupts off: `sie` zero and
  `sstatus.SIE` clear. The other harts are in the same state but stopped:
  they execute nothing until the kernel starts them (BEH-SBI-010), as a
  kernel expects of firmware that has hart state management. The rest is as OpenSBI leaves a hart on this machine,
  so that a kernel sees the same in either boot: `sstatus.FS` dirty, `stvec`
  at the kernel, `scounteren` allowing U-mode `time`, `stimecmp` zero, every
  counter and Sstc enabled for S-mode, the cache-block instructions enabled,
  and the three supervisor interrupts delegated. Two things differ from
  firmware, which has M-mode code to fall back on. Every exception that can be
  delegated is, except the environment call from S-mode; and one PMP entry
  gives S-mode and U-mode all of memory. No interrupt for M-mode is enabled
  or pending.
- **BEH-BOOT-009** In a kernel boot a trap that is to be taken in M-mode ends
  the slice with the fatal-error stop reason, since no software is there to
  take it. Nothing a kernel does causes one. `mcause`, `mepc` and `mtval` say
  what it was.
- **BEH-BOOT-010** A stock Linux kernel, configured and built for mym's device
  tree with no source patches, must boot to a shell in a kernel boot: with no
  firmware, from the kernel file alone.

## Supervisor binary interface

In a kernel boot mym provides the supervisor binary interface, as version 2.0
of the RISC-V SBI specification describes it. It has what a Linux kernel needs
on this machine and no more.

- **BEH-SBI-001** In a kernel boot an `ecall` executed in S-mode is an SBI
  call: the extension is in `a7`, the function in `a6` and the arguments in
  `a0` to `a5`, and the call leaves its error in `a0` and its value in `a1`
  and changes no other register. It takes no trap: the instruction retires,
  as one instruction of guest time, and leaves no LR/SC reservation behind,
  as the trap it would be under firmware leaves none. In a firmware boot the
  same instruction traps as the architecture says.
- **BEH-SBI-002** The base extension reports specification version 2.0, the
  implementation ID `0x6d796d`, which is no registered implementation's, mym's
  version as the implementation version (major in bits 16 up, minor in bits 8
  to 15, patch in bits 0 to 7), the machine's `mvendorid`, `marchid` and
  `mimpid`, and for each extension whether it is implemented.
- **BEH-SBI-003** The extensions are base, timer (`TIME`), system reset
  (`SRST`), debug console (`DBCN`) and, for a kernel that runs on several
  harts, IPI (`sPI`), remote fence (`RFNC`) and hart state management
  (`HSM`). A call to any other extension, or to a function one of these
  lacks, returns the not-supported error and does nothing. Absent in
  particular are the legacy calls.
- **BEH-SBI-004** The timer extension's one function sets `stimecmp`. The
  supervisor timer interrupt is then pending exactly while `time` has reached
  that value (Sstc), so setting a later one also clears it.
- **BEH-SBI-005** A system reset of type shutdown powers the machine off as
  the power device does, with exit code 0, or 1 if the reason given is a
  system failure. A cold or a warm reboot resets the machine. Any other type
  or reason returns the invalid-parameter error.
- **BEH-SBI-006** The debug console is the UART's two streams (BEH-DEV-031),
  without its registers. A write transmits bytes from guest physical memory to
  the frontend, in order with what the guest transmits through the UART; a
  read moves bytes the frontend supplied into guest memory and never waits;
  and a byte can be written from a register. One call moves at most a page,
  and returns how many bytes it moved. Memory that is not wholly RAM returns
  the invalid-parameter error.
- **BEH-SBI-007** The SBI has no state of its own. What a call changes is
  state of a hart or of a device, and so is in a digest of the machine. Which
  harts are started is state of the harts.
- **BEH-SBI-008** The IPI extension's one function makes the supervisor
  software interrupt pending on each hart it names that is started
  (BEH-TIME-007). Harts are named as the specification says, by a mask and
  the number of the hart its first bit stands for, or all of them by a base
  of all ones; a call that names a hart the machine does not have returns the
  invalid-parameter error and does nothing.
- **BEH-SBI-009** The remote fence extension has the functions for
  instructions (`remote_fence_i`) and for translations (`remote_sfence_vma`,
  with and without an address space), and names harts as the IPI extension
  does. When a fence of translations returns, no hart named executes another
  instruction with a translation it had cached before: each forgets all of
  them, whatever range was named. A fence of instructions has nothing to do,
  since a store to code is seen by every hart without one (IMP-INV-002). The
  functions for a hypervisor's guests are not supported.
- **BEH-SBI-010** Hart state management starts, stops and suspends harts.
  A hart that is stopped executes nothing and takes no interrupt. Starting
  one puts it at the address given, in S-mode, with its hart id in `a0`, the
  caller's value in `a1`, `satp` zero and `sstatus.SIE` clear; a hart that is
  not stopped returns the already-available error, a hart the machine does
  not have the invalid-parameter error, and an address outside RAM the
  invalid-address error. A hart stops itself, and the call does not return.
  The status of a hart is started, stopped, start pending or suspended. A
  suspend that keeps the hart's state is a wait for an interrupt, as WFI is,
  and returns when it ends; one that does not keep it is not supported.

## Memory map

Addresses follow the QEMU `virt` machine for the standard devices. The map is
fixed and not configurable.

| Base | Size | Device | Interrupt |
|---|---|---|---|
| `0x0010_0000` | `0x1000` | Power and reset | none |
| `0x0200_0000` | `0x1_0000` | CLINT | per-hart timer and software |
| `0x0c00_0000` | `0x60_0000` | PLIC | per-hart external |
| `0x1000_0000` | `0x100` | UART | PLIC 10 |
| `0x1000_1000` | 8 × `0x1000` | virtio-mmio slots | PLIC 1 to 8 |
| `0x1100_0000` | `0x1000` | Input | PLIC 12 |
| `0x4000_0000` | up to `0x1000_0000` | Framebuffer | none |
| `0x8000_0000` | configured | RAM | none |

- **BEH-MEM-001** The machine must place devices at the addresses above.
- **BEH-MEM-002** An access to an address with no device and no RAM must raise
  the access-fault exception for that kind of access.
- **BEH-MEM-003** RAM size is set at machine creation in whole mebibytes, from
  1 MiB to 64 GiB, and defaults to 256 MiB. RAM reads as zero at reset.

## Devices

Devices are modelled inside the machine. The frontend supplies only the far end
of each: bytes, events and files.

### Power and reset

- **BEH-DEV-001** The device must be compatible with the `sifive,test1` syscon
  device as used by stock Linux for power-off and reboot: a 32-bit write of
  `0x5555` powers off with exit code 0, `0x3333` with a code in the upper 16
  bits powers off with that code, and `0x7777` resets.

### CLINT

- **BEH-DEV-010** The device must provide `msip`, `mtimecmp` per hart and
  `mtime` at the SiFive CLINT register layout. Any hart may read and write
  any hart's registers. `mtime` reads follow BEH-TIME-004. A guest may write
  `mtime`, which sets it for every hart; it then advances from the value
  written, still only as instructions retire (BEH-TIME-001).

### PLIC

- **BEH-DEV-020** The device must implement the RISC-V PLIC specification with
  an M-mode and an S-mode context per hart: context 2*h* is hart *h*'s M-mode
  and 2*h* + 1 its S-mode.
- **BEH-DEV-021** The PLIC has 31 interrupt sources and eight priority levels.
  Every source is level-triggered: it is pending while its device holds the
  line high and its interrupt is not claimed and awaiting completion.

### UART

- **BEH-DEV-030** The device must be a 16550-compatible UART that stock Linux
  drives as `ns16550a`.
- **BEH-DEV-031** Bytes the guest transmits must be delivered to the frontend
  in order and without loss. Bytes the frontend supplies become receivable at
  the next slice boundary. Baud-rate settings are accepted and have no effect.

- **BEH-DEV-032** The UART must raise its interrupt for received data and for
  an empty transmitter, each when enabled. The transmitter is always empty, so
  that interrupt is raised when it is enabled and after each byte sent, and is
  acknowledged by reading the interrupt identification register.

### Framebuffer

- **BEH-DEV-040** When present, the framebuffer is a plain memory region of
  `width × height` 32-bit XRGB pixels, row by row from the top left, with no
  padding. Resolution is set at machine creation.
- **BEH-DEV-041** It must be described in the device tree as a
  `simple-framebuffer` so that stock Linux can draw to it without a new driver.
- **BEH-DEV-042** It has no control registers, no interrupt, and no
  synchronisation. A frontend may read it at any time and may see a partly
  drawn frame.

### Input

- **BEH-DEV-050** When present, the input device must be compatible with the
  Goldfish events device that stock Linux drives through the
  `google,goldfish-events-keypad` device-tree binding.
- **BEH-DEV-051** It must advertise key, relative-pointer and absolute-pointer
  capabilities, and deliver each frontend event as a type, code and value using
  Linux input event numbering.
- **BEH-DEV-052** Events must be delivered in the order the frontend supplied
  them. Events supplied while the device's queue is full are dropped and the
  frontend is told.

### Virtio

Every virtio device of the machine is in one of the eight virtio-mmio slots.
So far the only ones are the disks.

- **BEH-DEV-070** Each slot must be a virtio device over MMIO as version 1.2
  of the virtio specification describes it, with the register interface of
  version 2 only: the legacy interface is not offered. Slot *n*, counted from
  1, raises PLIC source *n*. A slot that holds a device is described in the
  device tree as `virtio,mmio`. One that holds none is not described, and
  reads as device ID 0, which is how the specification says a slot is empty.
  A register is 32 bits wide and is read and written whole: an access of
  another width, or one that is not aligned, raises an access fault. A
  device's configuration may be read at any width.
- **BEH-DEV-071** A device must offer only the features it implements, and
  `VIRTIO_F_VERSION_1` among them: a driver that does not accept that one is
  not given `FEATURES_OK`. Queues are split virtqueues of at most 256
  entries. Packed queues, indirect descriptors and the event index are not
  offered.
- **BEH-DEV-072** Everything a driver puts in a queue is the guest's to
  choose, and none of it may harm the machine (BEH-SEC-001, BEH-SEC-002). A
  buffer that is not wholly RAM, a chain that leaves the descriptor table,
  loops or is longer than the queue, a buffer the device is to read after one
  it is to write, an index that says more is available than the queue
  holds, and a chain that is no request of the device (for a disk, one with
  no room for its header or for its status) must each leave the device
  needing a reset: it sets
  `DEVICE_NEEDS_RESET`, raises its configuration-change interrupt if the
  driver is ready for one, and does nothing more until the driver resets it.
  No slice ends for it.
- **BEH-DEV-073** A driver's reset of a device, and a reset of the machine,
  must leave the device as it was when the machine was created, but for what
  a disk holds (BEH-DEV-061).

### Disks

A **disk** is a virtio block device. What it holds comes from a disk file,
which the guest can never change
([ADR-0010](../adr/0010-a-disk-is-a-raw-file-and-a-delta.md)).

- **BEH-DEV-060** A machine must have the disks its configuration names, at
  most four, in the virtio-mmio slots from the first in the order configured.
  A disk is as large as its disk file, a host file named by the frontend, and
  holds that file's bytes, from the first, with whatever the guest has
  written since in place of them (BEH-DEV-061). The file is raw: it has no
  header and no format. One that is empty, or whose size is not a multiple
  of 512 bytes, is refused when the machine is created.
- **BEH-DEV-061** A write by the guest must not change the disk file. It goes
  to the disk's **disk delta**, which the machine holds, and a read finds
  there what was written. A delta lasts as long as the machine: a reset of
  the machine keeps it, as a reboot keeps what is on a disk, and only a
  **commit** empties it (BEH-DEV-066).
- **BEH-DEV-062** A disk must offer reading, writing and flushing, in sectors
  of 512 bytes, through one queue, and `VIRTIO_BLK_F_RO` where it is
  configured read-only. It states the size of a sector and the largest
  request it takes: 254 buffers of at most 64 KiB each
  (`VIRTIO_BLK_F_BLK_SIZE`, `SEG_MAX`, `SIZE_MAX`). It offers no other
  feature of the block device: discard, write-zeroes, several queues, a
  topology and a lifetime among those it lacks. A request of a type it does not have is answered with the
  unsupported status.
- **BEH-DEV-063** A request that reaches past the end of the disk, whose data
  is not a whole number of sectors or is more than the largest request
  (BEH-DEV-062), or that writes to a read-only disk must be answered with
  the I/O error status and change nothing. What one notification can cost
  the host is thereby bounded (BEH-SEC-002). A flush succeeds
  and does nothing more: nothing the guest does reaches the host's storage.
- **BEH-DEV-064** A delta must hold no more than the disk's write capacity,
  which the configuration sets. It is counted in blocks of 4 KiB that the
  guest has written to, however much of each. A write that would take the
  delta past the capacity is answered with the I/O error status and changes
  nothing; a write to blocks already in the delta always succeeds. A guest
  can therefore take no more of the host's memory than was allowed it.
- **BEH-DEV-065** A request must be carried out in full while the driver
  notifies the queue: when the store to the notification register has
  retired, the data has moved, the request is in the used ring and the
  interrupt is raised, unless the driver asked for none. A disk therefore
  takes no guest time, and between instructions nothing is under way
  ([ADR-0011](../adr/0011-a-disk-completes-a-request-at-the-notification.md)).
  Where several harts notify, their requests are carried out one at a time,
  in an order that is unspecified (BEH-DET-004).
- **BEH-DEV-066** A commit, which only the frontend can ask for, must write
  the delta into the disk file, have the host make it durable, and empty the
  delta. The guest sees nothing of it: the disk holds what it held. A commit
  that fails leaves the delta whole, so that it can be made again, though
  the file may by then hold some of it.
- **BEH-DEV-067** If the host fails to read a disk file, or gives fewer bytes
  than the file was found to have, the slice must end with the host-error
  stop reason, and the guest must not be given a result made of it. An I/O
  error status would have shown the guest something of the host
  (BEH-DET-003).

A disk file is the frontend's to keep unchanged while a machine has it: mym
writes it only in a commit, and does not notice another's write, except when
a snapshot is restored (INT-SNAP-006).

Not specified yet: networking, audio, a real-time clock and a source of
entropy, which milestone 5 specifies and implements with the framebuffer and
the input device, and a GPU-backed display, which is later still.

## Security

- **BEH-SEC-001** Guest code is untrusted. No guest behaviour may cause the
  machine process to read or write host memory outside the machine's own state,
  to access host files other than the configured disk files, or to execute
  host code not generated by mym.
- **BEH-SEC-002** A guest must not be able to crash or hang the machine
  process. A slice must always end within a bounded time of its budget being
  exhausted or a stop being requested.

## Deviations

Every place mym knowingly differs from the RISC-V specifications:

| Deviation | Requirement | Decision |
|---|---|---|
| Floating-point rounding modes, exception flags and NaN payloads are best effort | BEH-FP-005 | [ADR-0002](../adr/0002-floating-point-uses-host-arithmetic.md) |
| Store-conditional can succeed after another hart changed the value and changed it back | BEH-ATOM-002 | [ADR-0004](../adr/0004-lr-sc-emulated-with-compare-and-swap.md) |
| Each hart sees its own view of time within a slice, so harts can briefly disagree about `mtime` | BEH-TIME-004 | [ADR-0003](../adr/0003-harts-run-on-parallel-host-threads.md) |
| A trap takes guest time, as if it were an instruction | BEH-TIME-008 | Needed for BEH-SEC-002 |
