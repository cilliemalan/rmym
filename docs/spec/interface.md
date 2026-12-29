# Interface

How software outside the machine uses it. There are three surfaces: the C API
in `include/mym/mym.h`, the **control protocol** spoken by the **machine
process**, and the `mym` command line. Conventions are those of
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
| Hart count | 1 | Number of harts. |
| RAM size | 256 MiB | Whole mebibytes, 1 MiB to 64 GiB. |
| Instructions per tick | 100 | *R* in BEH-TIME-002. |
| Tier policy | auto | `auto`, `interpreter-only`, or `jit-forced`. |
| JIT threads | derived from host cores | Background compilation threads. |
| Framebuffer | absent | Width and height in pixels, or absent. |
| Input device | absent | Present or absent. |
| Block device | absent | Host file path and read-only flag, or absent. |

Fields are added to the configuration structure in the milestone that
implements them. Milestone 1 has the first five; a hart count other than 1, and
`jit-forced`, are refused as unsupported.

- **INT-CFG-001** The configuration is a versioned structure: its first field
  states its size, so fields can be added without breaking existing callers.
- **INT-CFG-002** Creation must fail with an invalid-argument status, and
  create nothing, if any field is out of range.
- **INT-CFG-003** `jit-forced` compiles every region before first execution and
  never interprets where compiled code is possible. It exists for testing. On a
  host with no JIT backend it must fail at creation.
- **INT-CFG-004** Tier policy and JIT threads must have no effect on guest-visible
  behaviour (BEH-DET-001).

## Operations

Names are the C functions; each takes the machine as its first argument and
returns a `mym_status` unless noted. `mym.h` is the reference for arguments and
for what each status means.

Implemented so far (milestone 1): lifecycle, running, the UART, registers, CSRs,
memory, breakpoints and single-stepping. Still to come, with their milestones:
`mym_machine_translate` and the trace (2), the input device, framebuffer and
snapshots (4).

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
| `mym_machine_reset` | Return to the reset state and reload the images. |

- **INT-OP-001** Images may be loaded only before the first slice. Loading
  afterwards must fail with an invalid-state status.
- **INT-OP-002** An image that does not fit in RAM, or an ELF that is not a
  64-bit little-endian RISC-V executable, must be refused without changing the
  machine.
- **INT-OP-003** Loading and setting the entry point are allowed again after a
  reset, until the next slice. The machine keeps its own copy of every image,
  to reload at reset.

### Running

| Operation | Purpose |
|---|---|
| `mym_machine_run` | Run one slice of a given number of ticks; reports the stop reason. |
| `mym_machine_request_stop` | End the current slice early. |

- **INT-RUN-001** `mym_machine_run` blocks until the slice ends, and reports the
  stop reason, the hart concerned where there is one, the guest exit code for
  power-off, and the ticks actually advanced.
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
| `mym_machine_trace_read` | Take trace records. |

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
  the new value. The format is specified with the differential tests that
  consume it.
- **INT-DBG-005** Enabling the trace must not change guest-visible behaviour.
- **INT-DBG-006** mym has no built-in debugger server. Source-level debugging
  from VS Code is provided by a separate executable that speaks the GDB remote
  protocol on one side and these operations on the other, to which VS Code's
  existing debug adapters connect.

### Snapshots

| Operation | Purpose |
|---|---|
| `mym_machine_snapshot` | Serialise the complete machine state. |
| `mym_machine_restore` | Create a machine from a **snapshot**. |

- **INT-SNAP-001** A snapshot contains the configuration and all state of
  harts, RAM and devices, and nothing derived, such as compiled code.
- **INT-SNAP-002** A snapshot must be portable across host operating systems
  and architectures. It states the mym version that wrote it; restore is
  guaranteed only for the same version and must cleanly refuse any other it
  cannot read.
- **INT-SNAP-003** A one-hart machine restored from a snapshot must continue
  exactly as the original would have (BEH-DET-002).
- **INT-SNAP-004** A snapshot is untrusted input. A malformed one must be
  refused without undefined behaviour.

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
  payload layout of each message type is tabulated with its operation when the
  protocol is implemented, and that table is part of this document.

A frontend must assume the machine process may be compromised by its guest
(BEH-SEC-001): it validates every length and value in a reply.

## Command line

`mym` has no user interface. It has two modes and a version flag.

- **INT-CLI-001** `mym --version` prints the version and exits with status 0.
- **INT-CLI-002** `mym serve` runs as a machine process speaking the control
  protocol.
- **INT-CLI-003** `mym run [options] <image>...` creates a machine, loads the
  images, connects the UART to standard input and output, runs slices until the
  guest powers off, and exits with the guest's exit code. Options set the
  configuration fields, load raw images at stated addresses, and set the entry
  point; `mym --help` lists them.
- **INT-CLI-004** In `run` mode, end of input on standard input must not stop
  the machine. Any failure of mym itself (bad usage, an image that cannot be
  loaded, a fatal error, a guest left idle with no more input to come) exits
  with status 125 and a message on standard error. So that 125 is never a
  guest's code, guest exit codes above 124 are reported as 124.
- **INT-CLI-005** `mym run` must behave identically on every run for a one-hart
  machine given the same images, options and input bytes, with input delivered
  at the same slice boundaries. A flag that feeds all of standard input before
  the first slice makes this hold for piped input.
