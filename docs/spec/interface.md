# Interface

How software outside the machine uses it. There are three surfaces: the C API
in `include/mym/mym.h`, the **control protocol** spoken by the **machine
process**, and the `mym` command line, which can also run a **container
image** in a machine ([Container runs](#container-runs)). Conventions are those of
[`behaviour.md`](behaviour.md).

## One definition, two bindings

- **INT-GEN-001** The C API is the single definition of what a machine can do.
  Every control-protocol request must correspond to exactly one C API function,
  and every C API function that operates on a machine must have a
  control-protocol request.
- **INT-GEN-002** The `mym` executable must use only `mym.h`. In machine-process
  mode it is a loop that decodes a request, calls the API, and encodes the
  reply.
- **INT-GEN-003** Neither binding is stable before version 1.0.

## Machine configuration

A machine is created from a configuration that cannot change afterwards.

| Field | Default | Meaning |
|---|---|---|
| Hart count | 1 | Number of harts, 1 to 64. |
| RAM size | 256 MiB | Whole mebibytes, 1 MiB to 64 GiB. |
| Instructions per tick | 100 | *R* in BEH-TIME-002. |
| Tier policy | auto | `auto`, `interpreter-only`, or `jit-forced`. |
| JIT threads | derived from host cores | Background compilation threads, of which at most 16 are started. |
| Framebuffer | absent | Width and height in pixels, or absent. |
| Input device | absent | Present or absent. |
| Disks | none | Up to four **disks**, each a disk file and how it is used (INT-CFG-005). |

Fields are added to the configuration structure in the milestone that
implements them. So far it has the first five and the disks; `jit-forced`
is refused as unsupported on a host the JIT has no backend for.

- **INT-CFG-001** The configuration is a versioned structure: its first field
  states its size, so fields can be added without breaking existing callers.
- **INT-CFG-002** Creation must fail with an invalid-argument status, and
  create nothing, if any field is out of range.
- **INT-CFG-003** `jit-forced` compiles every region before first execution and
  never interprets where compiled code is possible. It exists for testing. On a
  host with no JIT backend it must fail at creation.
- **INT-CFG-004** Tier policy and JIT threads must have no effect on guest-visible
  behaviour (BEH-DET-001).
- **INT-CFG-005** A disk is configured by four things: the path of its **disk
  file**, as UTF-8 on every host; whether it is read-only to the guest;
  whether it may be committed; and its write capacity, in bytes, which is
  1 GiB unless stated and is a whole number of 4 KiB blocks (BEH-DEV-064).
  The disks take the virtio-mmio slots in the order given (BEH-DEV-060).
  Creation opens every disk file, for writing as well only where the disk may
  be committed, and opens none later. It fails with the invalid-argument
  status for more than four disks, a capacity that is not whole blocks, or a
  disk that is both read-only and to be committed; with the invalid-image
  status for a file that is empty or not whole sectors; and with the
  host-failure status for a file that cannot be opened. A read-only disk has
  no delta, and its capacity is not looked at.

## Operations

Names are the C functions; each takes the machine as its first argument and
returns a `mym_status` unless noted. `mym.h` is the reference for arguments and
for what each status means.

Implemented so far (milestones 1, 2 and 4, and kernel boot): lifecycle,
running, the UART, registers, CSRs, memory, translation, breakpoints,
single-stepping, the trace, snapshots and disks. Still to come, in milestone
5: the input device and the framebuffer.

### Lifecycle

| Operation | Purpose |
|---|---|
| `mym_version` | Library version string. No machine. |
| `mym_status_string` | Description of a status. No machine. |
| `mym_machine_config_init` | Fill a configuration with the defaults. No machine. |
| `mym_machine_create` | Create a machine from a configuration. |
| `mym_machine_destroy` | Destroy a machine. |
| `mym_machine_load_elf` | Load an ELF image from caller memory. |
| `mym_machine_load_raw` | Load raw bytes at a guest physical address. |
| `mym_machine_set_entry` | Override the entry point. |
| `mym_machine_load_kernel` | Load a kernel, and make this a kernel boot. |
| `mym_machine_load_initrd` | Supply the initrd, which the machine places and names in the device tree. |
| `mym_machine_set_command_line` | Set the command line the device tree carries. |
| `mym_machine_reset` | Return to the reset state and reload the images. |

- **INT-OP-001** Images may be loaded only before the first slice. Loading
  afterwards must fail with an invalid-state status.
- **INT-OP-002** An image that does not fit in RAM, or an ELF that is not a
  64-bit little-endian RISC-V executable, must be refused without changing the
  machine.
- **INT-OP-003** Loading and setting the entry point are allowed again after a
  reset, until the next slice. The machine keeps its own copy of every image,
  to reload at reset.
- **INT-OP-004** The initrd and the command line (BEH-BOOT-006) are given when
  images may be loaded, and are kept across a reset as images are. The machine
  holds one of each: giving another replaces the first, and an empty one
  removes it. Either leaves the machine in its reset state, because the device
  tree changes and may move. A command line is text of at most 65536 bytes
  with no NUL in it.
- **INT-OP-005** Loading a kernel is what selects a kernel boot (BEH-BOOT-007):
  there is no other switch. It is allowed when images may be loaded, is kept
  across a reset, and leaves the machine in its reset state. Another kernel
  replaces the first; nothing removes one. The addresses of the kernel, the
  initrd and the device tree are the machine's to choose and are not given by
  the caller. Mixing the two boots is refused with the invalid-state status,
  whichever came first.

### Running

| Operation | Purpose |
|---|---|
| `mym_machine_run` | Run one slice of a given number of ticks; reports the stop reason. |
| `mym_machine_request_stop` | End the current slice early. |

- **INT-RUN-001** `mym_machine_run` blocks until the slice ends, and reports the
  stop reason, the hart concerned where there is one (the hart that reached
  the breakpoint, or that asked for the power-off or the reset), the guest
  exit code for power-off, and the ticks actually advanced.
- **INT-RUN-002** `mym_machine_request_stop` may be called from any thread at
  any time, including from a signal handler. If no slice is running it applies
  to the next one.

### Devices

| Operation | Purpose |
|---|---|
| `mym_machine_uart_write` | Supply bytes for the guest to receive. |
| `mym_machine_uart_read` | Take bytes the guest transmitted. |
| `mym_machine_input_event` | Supply one input event: type, code, value. |
| `mym_machine_framebuffer` | Describe the framebuffer: location, width, height, stride. |

- **INT-DEV-001** There are no callbacks into caller code. Device output
  accumulates inside the machine and the caller collects it between slices.
- **INT-DEV-002** Transmitted UART bytes must never be dropped. If the caller
  does not collect them, the machine retains them.
- **INT-DEV-003** In the C binding the framebuffer location is a pointer valid
  for the life of the machine. In the control-protocol binding it is the name of
  a shared-memory object.

### Disks

| Operation | Purpose |
|---|---|
| `mym_machine_disk_commit` | Write a disk's delta into its disk file (BEH-DEV-066). |

- **INT-DISK-001** A **commit** names a disk by its place in the
  configuration, counted from 0. It is made between slices, in any state but
  after a fatal error: after a power-off in particular, which is when a
  frontend that wants a guest's work kept will make it. A disk the machine
  does not have is refused with the invalid-argument status, and one not
  configured to be committed with the invalid-state status. Committing an
  empty delta succeeds and writes nothing.
- **INT-DISK-002** A commit the host fails reports the host-failure status and
  leaves the machine as it was, the delta with it (BEH-DEV-066). It can be
  made again.
- **INT-DISK-003** A commit changes the disk file, and so what a snapshot
  taken before it expects of the file (INT-SNAP-006): such a snapshot can no
  longer be restored with that file. Keeping a copy of the file from before
  is the frontend's affair.

### Inspection and debugging

| Operation | Purpose |
|---|---|
| `mym_machine_read_register` / `write_register` | Integer, floating-point and program-counter registers of a hart. |
| `mym_machine_read_csr` / `write_csr` | A CSR of a hart. |
| `mym_machine_read_memory` / `write_memory` | Guest physical memory. |
| `mym_machine_translate` | Translate a guest virtual address as a hart would. |
| `mym_machine_add_breakpoint` / `remove_breakpoint` | Breakpoint at a guest virtual address on a hart. |
| `mym_machine_step` | Run one hart for one instruction. |
| `mym_machine_set_trace` | Enable or disable the instruction trace. |
| `mym_machine_trace_read` | Take whole trace records, oldest first. |

- **INT-DBG-001** Inspection operations are defined only while no slice is
  running.
- **INT-DBG-007** Memory operations reach RAM only. Device registers are not
  memory: reading one can change the device, so a range that is not wholly RAM
  is refused.
- **INT-DBG-008** A slice stops at a breakpoint before the instruction there
  executes, except for the first instruction of the slice, so that running on
  from a breakpoint makes progress. A step runs one hart until it has retired
  one instruction or taken one trap.
- **INT-DBG-002** Frontend breakpoints must be invisible to the guest: guest
  memory and guest-readable state are unchanged by them.
- **INT-DBG-003** A CSR write through this interface is subject to the same
  legalisation as a guest write from M-mode. Memory writes through this
  interface must invalidate affected compiled code exactly as guest writes do.
- **INT-DBG-004** A trace record describes one retired instruction or one trap:
  hart, program counter, instruction bits, privilege mode, and each integer
  register, floating-point register, CSR and memory location it changed, with
  the new value. `mym.h` specifies the layout of a record. CSRs that are views
  of another (`sstatus`, `sie`, `sip`, `fcsr`) are reported as the register
  that holds the state, and the counters, which every instruction changes,
  are not reported. A memory change is reported at the virtual address the
  instruction stored to. An SBI call (BEH-SBI-001) is a retired `ecall`, and
  memory it wrote is reported at its physical address, which is how the call
  names it. What a device writes to RAM while it carries out a request
  (BEH-DEV-065) is not the instruction's store and is not reported.
- **INT-DBG-005** Enabling the trace must not change guest-visible behaviour.
- **INT-DBG-009** Trace records accumulate inside the machine until the
  frontend reads them (INT-DEV-001), whole records at a time. So that they
  cannot grow without limit, a slice ends with the trace-full stop reason once
  1 MiB of records is unread, and no slice makes progress until some are read.
- **INT-DBG-010** `mym_machine_translate` translates as the hart would at that
  moment for the stated kind of access (read, write or execute), using its
  privilege mode, `mstatus`, page tables and PMP, and changes nothing. An
  address whose access would fault is reported with its own status, not as an
  invalid argument.
- **INT-DBG-006** mym has no built-in debugger server. Source-level debugging
  from VS Code is provided by a separate executable that speaks the GDB remote
  protocol on one side and these operations on the other, to which VS Code's
  existing debug adapters connect.

### Snapshots

| Operation | Purpose |
|---|---|
| `mym_machine_snapshot` | Serialise the complete machine state, into the machine. |
| `mym_machine_snapshot_read` | Take the next bytes of the **snapshot** last taken. |
| `mym_machine_restore` | Create a machine from a snapshot. |

- **INT-SNAP-001** A snapshot contains the configuration and all state of
  harts, RAM and devices, and nothing derived, such as compiled code. The
  state of a machine includes what it loads again at a reset, its images, and
  whatever of a device the frontend has not yet collected, such as UART
  output. It does not include what is the frontend's and not the machine's:
  the trace and its unread records, breakpoints, and a stop that was
  requested. Nor does it include the host's choices, the tier policy and the
  JIT threads, which whoever restores it makes again.
- **INT-SNAP-006** Of a disk a snapshot holds its size, whether it is
  read-only, its write capacity, its delta and a SHA-256 digest of its disk
  file. It holds neither the file nor its path, which would mean nothing on
  another host (INT-SNAP-002). Whoever restores names a file for each disk
  again, in order, and says of each whether it may be committed. A restore
  is refused with the disk-mismatch status, and creates nothing, if the
  files are not as many as the disks, or one differs in size or in digest
  from what the snapshot states.
- **INT-SNAP-007** A disk file is read whole, to take its digest, only when
  a snapshot is taken and when one is restored: a machine that is never
  snapshotted reads only what its guest asks for. A machine may keep a digest
  it has taken until a commit changes the file. Taking a snapshot fails with
  the host-failure status, and changes nothing, if a file cannot be read.
- **INT-SNAP-002** A snapshot must be portable across host operating systems
  and architectures. It states the mym version that wrote it; restore is
  guaranteed only for the same version and must cleanly refuse any other it
  cannot read.
- **INT-SNAP-003** A one-hart machine restored from a snapshot must continue
  exactly as the original would have (BEH-DET-002).
- **INT-SNAP-004** A snapshot is untrusted input. A malformed one must be
  refused without undefined behaviour, and so must one that is well formed
  and describes a state no machine could be in.
- **INT-SNAP-005** A snapshot is taken between slices, in any state but after
  a fatal error or a host error, and taking one changes nothing of the machine. It
  accumulates inside the machine like any other output (INT-DEV-001): the
  caller is told its size and collects it in as many pieces as it likes, and
  once it has all of it the machine holds it no longer. A second snapshot
  replaces what was left of the first.

## C API rules

- **INT-C-001** `mym.h` must remain valid C99. No exception may cross it.
- **INT-C-002** A machine must be driven by one thread at a time. Concurrent
  calls on the same machine are undefined, with the single exception of
  `mym_machine_request_stop`. Different machines are independent.
- **INT-C-003** Threads the library creates for harts and compilation must never
  be visible to the caller, and none may outlive `mym_machine_destroy`.
- **INT-C-004** Every function that can fail returns a `mym_status`. Status
  values are part of the ABI and are only ever appended. Output parameters are
  left in a defined state on failure.
- **INT-C-005** The library must not write to standard output or standard
  error, install signal handlers visible to the caller, or change process-wide
  state such as the floating-point environment of caller threads.

## Control protocol

- **INT-PROTO-001** The **frontend** starts the machine process as a child and
  owns its lifetime. Requests arrive on the child's standard input and replies
  leave on its standard output. If standard input closes, the machine process
  must exit promptly.
- **INT-PROTO-002** Standard error carries human-readable log text only. A
  frontend must not parse it.
- **INT-PROTO-003** Every message is a frame: a fixed header, then a payload.
  All integers are little-endian with fixed widths.

  | Header field | Width | Meaning |
  |---|---|---|
  | Payload length | 32 bits | Bytes following the header. |
  | Message type | 16 bits | Which operation. |
  | Flags | 16 bits | Bit 0 set on replies; others zero. |
  | Sequence number | 32 bits | Chosen by the frontend; echoed in the reply. |

- **INT-PROTO-004** The first exchange is a handshake: the frontend sends a
  magic value and the protocol version it speaks, and the machine process
  replies with its own. On a mismatch the machine process replies with a refusal
  and exits. No other request is valid before the handshake.
- **INT-PROTO-005** Every request gets exactly one reply, beginning with a
  `mym_status`. Requests are processed strictly in order.
- **INT-PROTO-006** The one exception to ordering is stop: a stop request
  received while a run request is in progress takes effect immediately, and is
  replied to after the run's reply.
- **INT-PROTO-007** A frame that is malformed, too long, or of an unknown type
  must produce an error reply, never a crash. The machine process treats the
  frontend as trusted to operate the machine but not to be bug-free.
- **INT-PROTO-008** Shared-memory objects are created by the machine process and
  named in a reply. The framebuffer is the only one. The frontend must treat its
  contents as untrusted data.
- **INT-PROTO-009** One machine process hosts exactly one machine. The create
  request may succeed once.
- **INT-PROTO-010** The encoding uses no third-party serialisation format. The
  payload layout of each message type is tabulated below, and that table is
  part of this document.
- **INT-PROTO-011** A payload may be at most 256 MiB; an image larger than that
  is loaded in pieces. A frame that claims more is refused as soon as its
  header arrives, and its payload is then passed over. A request may ask for at
  most 16 MiB in one reply.
- **INT-PROTO-012** When the machine is destroyed, or the handshake refused,
  the machine process replies and then exits with status 0. It also exits with
  status 0 when standard input closes, ending any slice in progress first.

### Messages

The protocol is version 2 and its magic value is `0x314d594d` (the bytes
`MYM1`). A reply has the type and sequence number of its request, and its
payload begins with a 32-bit `mym_status`. Fields are listed in order, with
their widths in bits; *bytes* is the rest of the payload. A request whose
payload has the wrong length for its type is answered with the
invalid-argument status, an unknown type with unsupported, and anything but
the handshake before the handshake, or anything that needs the machine when
there is none, with invalid-state. On failure a reply carries its status and
zeroes for fixed fields, and no bytes.

| Type | Request | C function | Request payload | Reply after the status |
|---|---|---|---|---|
| 1 | Hello | (handshake) | magic 32, version 32 | magic 32, version 32, library version as text |
| 2 | Create | `mym_machine_create` | hart count 32, instructions per tick 32, RAM MiB 64, tier policy 32, JIT threads 32, disk count 32, zero 32, and for each disk: write capacity 64, flags 32, path length 32, the path | |
| 3 | Destroy | `mym_machine_destroy` | | |
| 4 | Load ELF | `mym_machine_load_elf` | bytes | |
| 5 | Load raw | `mym_machine_load_raw` | address 64, bytes | |
| 6 | Set entry | `mym_machine_set_entry` | address 64 | |
| 7 | Reset | `mym_machine_reset` | | |
| 8 | Run | `mym_machine_run` | ticks 64 | stop reason 32, hart 32, exit code 32, zero 32, ticks 64 |
| 9 | Request stop | `mym_machine_request_stop` | | |
| 10 | UART write | `mym_machine_uart_write` | bytes | |
| 11 | UART read | `mym_machine_uart_read` | capacity 32 | bytes |
| 12 | Read register | `mym_machine_read_register` | hart 32, number 32 | value 64 |
| 13 | Write register | `mym_machine_write_register` | hart 32, number 32, value 64 | |
| 14 | Read CSR | `mym_machine_read_csr` | hart 32, address 32 | value 64 |
| 15 | Write CSR | `mym_machine_write_csr` | hart 32, address 32, value 64 | |
| 16 | Read memory | `mym_machine_read_memory` | address 64, size 32 | bytes |
| 17 | Write memory | `mym_machine_write_memory` | address 64, bytes | |
| 18 | Translate | `mym_machine_translate` | hart 32, access 32, address 64 | physical address 64 |
| 19 | Add breakpoint | `mym_machine_add_breakpoint` | hart 32, zero 32, address 64 | |
| 20 | Remove breakpoint | `mym_machine_remove_breakpoint` | hart 32, zero 32, address 64 | |
| 21 | Step | `mym_machine_step` | hart 32 | as Run |
| 22 | Set trace | `mym_machine_set_trace` | enabled 32 | |
| 23 | Trace read | `mym_machine_trace_read` | capacity 32 | bytes: whole trace records |
| 24 | Load initrd | `mym_machine_load_initrd` | bytes | |
| 25 | Set command line | `mym_machine_set_command_line` | bytes: the text, with no NUL | |
| 26 | Load kernel | `mym_machine_load_kernel` | bytes | |
| 27 | Snapshot | `mym_machine_snapshot` | | size 64 |
| 28 | Snapshot read | `mym_machine_snapshot_read` | capacity 32 | bytes |
| 29 | Restore | `mym_machine_restore` | tier policy 32, JIT threads 32, last 32, zero 32, bytes | |
| 30 | Disk commit | `mym_machine_disk_commit` | disk 32 | |
| 31 | Restore disk | `mym_machine_restore` | flags 32, bytes: the path | |

A snapshot may be larger than a frame, so Restore takes it in pieces
(INT-PROTO-011): each request carries the next bytes of it, and the one whose
`last` is 1 creates the machine from them all, as `mym_machine_restore` does
from the whole. Until then there is no machine. Like Create it succeeds once
(INT-PROTO-009), and a machine process has one or the other.

Bit 0 of a disk's flags says that it is read-only and bit 1 that it may be
committed; the others are zero, and in Restore disk bit 0 is too, since the
snapshot says which disks are read-only. A write capacity of 0 is the
default. A path is UTF-8, not empty, and has no NUL in it. Each Restore disk
names the file of the next disk of the snapshot, and all of them come before
the Restore whose `last` is 1; whether that Restore makes a machine or not,
the files named are then forgotten. Version 1 of the protocol had no disks:
its Create ended at the JIT threads.

`mym_version` is answered by the handshake. `mym_status_string` and
`mym_machine_config_init` operate on no machine and have no request: a
frontend sends every field of the configuration.

A frontend must assume the machine process may be compromised by its guest
(BEH-SEC-001): it validates every length and value in a reply.

## Command line

`mym` has no user interface. It has three modes and a version flag.

- **INT-CLI-001** `mym --version` prints the version and exits with status 0.
- **INT-CLI-002** `mym serve` runs as a machine process speaking the control
  protocol.
- **INT-CLI-003** `mym run [options] <image>...` creates a machine, loads the
  images, connects the UART to standard input and output, runs slices until the
  guest powers off, and exits with the guest's exit code. Options set the
  configuration fields, load raw images at stated addresses, set the entry
  point, and give the initrd and the command line; `mym --help` lists them.
- **INT-CLI-006** `mym run [options] --kernel <image>` is a kernel boot: it
  needs no ELF image and no firmware, and takes neither an ELF image nor an
  entry point. `--initrd` and `--append` give the initrd and the command line,
  in either boot.
- **INT-CLI-004** In `run` mode, end of input on standard input must not stop
  the machine. Any failure of mym itself (bad usage, an image that cannot be
  loaded, a fatal error, a host error, a commit that failed, a guest left idle
  with no more input to come) exits
  with status 125 and a message on standard error. So that 125 is never a
  guest's code, guest exit codes above 124 are reported as 124.
- **INT-CLI-005** `mym run` must behave identically on every run for a one-hart
  machine given the same images, options and input bytes, with input delivered
  at the same slice boundaries. A flag that feeds all of standard input before
  the first slice makes this hold for piped input.
- **INT-CLI-007** `mym run --disk <file>[,ro|,commit]` gives the machine a
  disk, and may be given up to four times; the disks are the machine's in
  that order. With `ro` the disk is read-only to the guest. With `commit` it
  is committed when the guest powers off, before `mym` exits, and never
  otherwise. With neither, what the guest writes is kept in the delta and is
  gone when `mym` exits. `--disk-capacity <size>` sets the write capacity of
  the disks that follow it.
- **INT-CLI-008** `mym run --container <layout> [options] [--] [arguments]`
  is a container run (INT-CTR-001). It takes neither an image nor `--disk`,
  `--raw` or `--entry`. What follows the options, from the first word that
  is no option or from `--`, is the command's arguments. `--entrypoint`,
  `--env`, `--workdir`, `--user`, `--volume`, `--no-cache` and `--verbose`
  are its own options, and are refused in any other run; the options that
  size the machine (`--harts`, `--ram`, `--tier`) are as ever, and `--append`
  adds to the kernel's command line.
- **INT-CLI-009** `mym image flatten <layout> -o <file>` writes the **root
  disk** of a container image to the file (INT-CTR-003) and exits with status
  0, or with 125 and a message if it could not. It creates no machine.

## Container runs

`mym run --container` runs a container image in a machine of its own: the
machine is the container. Nothing here is the core's. A container image is
turned into a disk before a machine sees it, and the rest is `mym`, a kernel
and a small init in the guest
([ADR-0012](../adr/0012-a-container-image-is-flattened-into-a-disk.md)).
[`guest/container`](../../guest/container/README.md) has the guest's side
of it.

- **INT-CTR-001** A container run must boot a kernel in a kernel boot, with
  the container image's **root disk** as the machine's first disk, read-only;
  run the image's entrypoint as the machine's one workload; connect it to the
  console; and exit with its exit code (INT-CLI-004). No container runtime
  runs in the guest.
- **INT-CTR-002** A container image is read from an OCI image layout on the
  host, a directory or a tar archive of one. `mym` fetches nothing from a
  registry and opens no network connection. Of an index it takes the
  manifest for `linux/riscv64`, and refuses an image that has none. Layers
  may be plain tar, gzip or zstd. The manifest, the configuration and every
  layer must have the SHA-256 digest the image names them by, or the image
  is refused.
- **INT-CTR-003** The root disk is an uncompressed EROFS filesystem holding
  the image's layers applied in order, with whiteouts and opaque directories
  honoured. It keeps directories, files, hard and symbolic links, owners,
  modes, modification times and extended attributes, but for an attribute
  in a namespace EROFS has no place for. Device nodes are left out. The same
  image must give the same root disk, byte for byte, on every host.
- **INT-CTR-004** Flattening must write nothing to the host but the root
  disk: no file of the image is ever created on the host's filesystem, so no
  name in a layer can reach outside it, and no host privilege is needed. A
  layout or a layer that is malformed is refused with a message, never with
  a crash (VER-FUZZ-001).
- **INT-CTR-005** Root disks are kept in a directory under the user's cache
  directory on each host, named by the digest of the image's manifest, and
  one that is there is used again. `--no-cache` neither reads nor writes
  there. `mym` deletes nothing from it. The environment variable `MYM_CACHE`
  names another directory to keep them in. Where there is no cache to be
  had, a root disk is made for the run and removed after it, as with
  `--no-cache`.
- **INT-CTR-006** The kernel and the initramfs of a container run are files
  on the host: those `--kernel` and `--initrd` name, or else `kernel` and
  `initramfs` in the directory the environment variable `MYM_SHARE` names,
  or else in `share/mym` beside the directory of the executable. Where
  neither is found `mym` exits with status 125 and says how they are built.
  mym ships neither (BEH-BOOT-004).
- **INT-CTR-007** The command is the image's Entrypoint followed by its Cmd.
  Arguments on the command line replace Cmd, and `--entrypoint` the
  Entrypoint, and Cmd with it. A command with no slash in its name is looked
  for in the directories of `PATH`. An image with no command, given none, is
  refused before there is a machine. The environment is the image's Env with each `--env
  <name>=<value>` over it; the working directory is WorkingDir or what
  `--workdir` says; the user is User or what `--user` says, by number or by
  a name that the image's `/etc/passwd` and `/etc/group` resolve, with the
  group after a colon; a user given alone has the group `/etc/passwd` gives
  it. `PATH` and `HOME` are set if the environment has neither, `HOME` to
  the user's home directory. The working directory is made if it is not
  there. The image's other settings (ExposedPorts, Volumes, Healthcheck, StopSignal)
  are ignored. A container has no network.
- **INT-CTR-008** These settings, and the volumes, reach the guest as one
  file in a cpio archive that `mym` appends to the initramfs. The root disk
  is the same for every run of an image, and the command line carries none
  of them.
- **INT-CTR-009** The init in the initramfs is the guest's first process. It
  must mount the root disk read-only with a tmpfs over it, so that what the
  container writes is in guest RAM and gone at power-off; mount `/proc`,
  `/sys`, `/dev`, and a tmpfs on `/tmp` and on `/run`; set the hostname;
  mount the volumes; run the command as the user, in the working directory,
  with the environment; adopt and reap orphaned processes; and pass the
  interrupt and terminate signals on to the command.
- **INT-CTR-010** When the command ends the init must sync and unmount the
  volumes and power the machine off with the command's exit code, or with
  128 plus the number of the signal that killed it, whatever other processes
  remain. The code goes to the power device (BEH-DEV-001). A command that
  could not be started is 127, or 126 where it was found and could not be
  executed. An init that cannot do its own work (mount the root disk or a
  volume, find the user) says why on the console and powers off with 125.
- **INT-CTR-011** The console is the UART, and is the command's standard
  input, output and error: output and error are one stream. The kernel is
  booted quiet, so that the stream holds only what the command wrote;
  `--verbose` lets the kernel's messages through. Every byte passes as it
  is, both ways: the init sets the console to do nothing a terminal does (no
  echo, no editing of lines, no signals from keys, no change to the ends of
  lines). So that this holds of the first byte of input too, the init says
  when it is so, with a word on the console that `mym` takes out of what it
  prints, and `mym` sends the command no input before it has seen it. There
  is no way to tell the command that its input has ended.
- **INT-CTR-012** `--volume <file>:<path>` gives the machine a further disk,
  a **volume**, which the init mounts at the path. Up to three may be given.
  The file is a raw disk file holding an ext4 filesystem. It is committed at
  power-off, as `--disk <file>,commit` is, unless `:ro` follows the path,
  which makes it read-only. `mym` neither creates nor formats one.
