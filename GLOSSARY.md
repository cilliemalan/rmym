# mym

A RISC-V machine emulator built to run inside a video game: performance comes before strict hardware fidelity, and the machine lives in its own process.

## Language

### Actors

**Machine**:
One emulated RV64 computer: its harts, memory and devices.
_Avoid_: VM, instance, emulator (the emulator is mym itself)

**Hart**:
One RISC-V hardware thread of a machine. The count is fixed when the machine is created.
_Avoid_: CPU, core, vCPU

**Guest**:
The software running inside a machine, and anything seen from its point of view.

**Host**:
The real computer and operating system that mym runs on.

**Machine process**:
The `mym` executable hosting exactly one machine. It has no user interface.
_Avoid_: Server, daemon, backend

**Frontend**:
The external program that starts and drives a machine process, such as the game or a debugger.
_Avoid_: Client, UI, controller

**Control protocol**:
The message interface between a frontend and a machine process.

### Execution

**Tier**:
One of the ways mym executes guest code: the interpreter or the JIT. Which tier ran an instruction is never visible to the guest.

**Retired instruction**:
A guest instruction that completed without trapping. The unit in which guest time is measured.

**Tick**:
One period of the guest timer. A tick passes for every fixed number of retired instructions, never with host time.
_Avoid_: Cycle, clock tick

**Slice**:
A span of guest time that the frontend asks a machine to advance by. Every hart receives the same budget of retired instructions for the slice, and frontend input reaches the machine only at slice boundaries.
_Avoid_: Quantum, frame, step

**Landing pad**:
An `lpad` instruction, where a guest that enables Zicfilp requires its indirect jumps to land. To the JIT it is a hint for a likely entry point, never a requirement.

**Region**:
The guest code reachable by direct branches from one entry point. The unit the JIT compiles.
_Avoid_: Block, trace, translation unit

**Translation context**:
What compiled code assumes of a hart: its privilege mode, where the page the code came from is in physical memory, and the CSR state the code relied on. Code compiled under one is never run under another.

**Code cache**:
The memory that holds compiled code. It has a fixed size, and when it fills, all of it is discarded.

**Image**:
Guest code or data that the frontend loads into a machine's memory before the first slice.
_Avoid_: ROM, binary, payload

**Firmware boot**:
The boot of a machine whose guest supplies everything that runs: its harts start in M-mode at the entry point of the images. What a machine does unless a kernel is loaded.

**Kernel boot**:
The boot of a machine into which the frontend loaded a kernel: mym places it, starts it in S-mode and answers its SBI calls itself, so that no firmware is needed.
_Avoid_: Direct boot, direct kernel boot

**Kernel**:
The flat RISC-V boot image (`Image`) that kernel boot starts. Any guest that carries that header and follows that convention, not only Linux.
_Avoid_: vmlinux, payload

**Stop reason**:
Why a slice ended and control returned to the frontend, such as budget exhausted, all harts idle, breakpoint, guest power-off, a fatal machine error, or a host error.
_Avoid_: Exit code, halt cause

### Storage

**Disk**:
A block device of a machine, as the guest sees it. A machine has up to four.
_Avoid_: Drive, block device (that is the virtio device a disk is), volume (see below)

**Disk file**:
The host file whose bytes a disk holds. It is raw, and the guest never changes it.
_Avoid_: Disk image, image (an image is loaded into memory), VHD

**Disk delta**:
The blocks the guest has written to a disk, which the machine holds in memory until a commit. It is state of the machine, and so is in a snapshot.
_Avoid_: Overlay (that is the guest's overlayfs), write layer, cache

**Commit**:
Writing a disk delta into its disk file and emptying it. Only the frontend asks for one.
_Avoid_: Flush (that is the guest's request, and reaches no file), save, sync

**Container image**:
An OCI image: a manifest, a configuration and layers. Always in both words.
_Avoid_: Image, Docker image

**Root disk**:
The disk file that `mym` makes of a container image by applying its layers: one read-only filesystem.
_Avoid_: Rootfs, flattened image

**Container run**:
A machine that runs the command of one container image and powers off with its exit code. The machine is the container.
_Avoid_: Container (alone, for the machine)

**Volume**:
A disk that a container run mounts at a path, for data that is to outlast the run.

**Trace**:
The record a machine keeps, when asked, of every retired instruction and every trap, with what each changed. The frontend collects it between slices.
_Avoid_: Log, commit log (that is the reference simulator's)

**Snapshot**:
The complete state of a machine captured at a slice boundary, from which the machine can be restored. It never contains compiled code.
_Avoid_: Save state, checkpoint, dump

**Entry point**:
A guest address at which a region begins, chosen because execution reaches it often by indirect jump, return or trap.

### Verification

**Reference simulator**:
The independent RISC-V simulator whose per-instruction state mym is compared against. Currently Spike.
_Avoid_: Golden model, oracle

**Tier equivalence**:
The property that a program run interpreter-only and run with the JIT forced produces identical machine state on a one-hart machine, as shown by its state digests.

**State digest**:
A 64-bit value computed from a machine's state (each hart's registers, CSRs and clock, and optionally RAM) at a slice boundary. Machines that were given the same images and operations have the same one. It is how tiers, hosts and repeated runs are compared.
_Avoid_: Hash, checksum, fingerprint

**Test kernel**:
A small guest written for mym that exercises privileged behaviour (S and U modes, paging, PMP, traps, interrupts) and boots in milliseconds.
