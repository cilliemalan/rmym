# mym

RISC-V machine emulator in C++20. Milestones 1 to 4 of 5 are implemented: an
RV64GC interpreter with M, S and U modes, Sv39 and PMP, its first devices, the
C API, `mym run` and `mym serve`, a JIT, which has a backend for x86-64 hosts
only so far, several harts, each on a host thread of its own, and snapshots.
Of milestone 5 it has disks, and on them `mym run --container` runs an OCI
container image (`src/cli/container`, `guest/container`). It boots Linux, under OpenSBI (a firmware boot) or from the kernel alone, by
an SBI of its own (a kernel boot, `src/core/sbi.cpp`). See `README.md` for the
layout and build presets.

`docs/spec` is the specification: behaviour, interface, implementation and
verification, with a stable identifier on every requirement. `GLOSSARY.md`
fixes the vocabulary and `docs/adr` records the decisions. Read the relevant
part before changing behaviour, and change the spec in the same change.

## Commands

```sh
cmake --preset debug && cmake --build --preset debug
./build/debug/bin/mymtest                               # all tests
./build/debug/bin/mymtest --gtest_filter='CApi.*'       # some tests
python3 tests/cli_test.py build/debug/bin/mym           # command-line tests
python3 tests/serve_test.py build/debug/bin/mym         # machine-process tests
./build/release/bin/mymharness random --seeds 1000      # random programs, every tier policy
python3 scripts/requirement_coverage.py                 # requirements no test cites
git ls-files '*.cpp' '*.hpp' '*.h' '*.c' | xargs clang-format -i
git ls-files '*.cpp' | xargs clang-tidy -p build/debug
cmake --preset fuzz && cmake --build --preset fuzz       # Clang, sanitizers, fuzzing targets
```

CI builds with GCC, Clang and MSVC, with warnings as errors, and checks
formatting. GCC accepts some things Clang refuses (a local that shadows a name
in a namespace, for one), so build with Clang as well before pushing: the
`fuzz` preset does, and runs `mymtest` under the sanitizers.

Run `mymtest` directly. ctest is deliberately not used.

The guest tests (upstream riscv-tests, the test kernel, and every instruction
compared with Spike) need a RISC-V Clang and a pinned Spike; `README.md` says
how to run them. Run them after any change to the interpreter, CSRs, traps,
address translation, the trace or the JIT. Without Spike,
`run_guest_tests.py --no-diff --digests <a file that need not exist>` still
runs every program under every tier policy and compares their state digests.
After a change to the JIT or to anything compiled code calls, also run
`mymharness random`, and `mymtest` from the `fuzz` preset, which is where
Clang and the sanitizers see generated code being called. After a change to
the decoder, the interpreter's loop or the JIT, also run the benchmarks
(`tests/guest/bench/run_benchmarks.py`, on a release build): the loop is
measured, and must not get slower. The Linux boot test is in
`tests/guest/linux`; run it after a change to the privileged architecture, a
device, the SBI or how a kernel is loaded. The container test is in
`tests/guest/container`, on a kernel and an init that `guest/container`
builds; run it after a change to disks, to what reads a container image or
writes a root disk, to the init, or to `mym run`. After a change to what a hart, a
device or the machine keeps, run the guest tests with `--digests`, which also
snapshot and restore each machine on its way. After a change to anything the
harts of a machine share, or to how they wait for one another, also run
`mymtest` from the `tsan` preset (`setarch -R ./build/tsan/bin/mymtest`), and
its `Harts*` tests a few hundred times over (`--gtest_repeat`): what goes
wrong between harts goes wrong rarely.

## Rules

- Always work on `main`: commit directly to it. Do not create feature branches or
  pull requests.
- `mym` uses only `include/mym/mym.h`. Never link it to `mymcore`. That
  includes the control protocol in `src/cli`, which `mymtest` compiles in to
  test: a source file added there must be added to `tests` too.
- Every C API function that operates on a machine has a control-protocol
  request, tabulated in `docs/spec/interface.md`. Add both together.
- A value from the guest or from a protocol frame is checked before it is
  converted to an enumeration or used as a size.
- What reads a container image and writes a root disk is `mymcontainer`
  (`src/cli/container`): it includes nothing of `src/core` and links nothing
  of it, and neither the core nor `libmym` links it or zlib or zstd. A
  container image is untrusted: every length read from one is checked before
  it is a size, and no name from one ever becomes a path on the host
  (IMP-CTR-002). `src/common` holds what both sides are built with, and
  depends on neither.
- `mymtest` compiles `src/capi/capi.cpp` in and links `mymcore`. Never link it to
  `libmym` as well: that puts two copies of the core in one process. New C API
  source files must be added to both `src/capi` and `tests`.
- `mym.h` stays valid C99. Exceptions must not cross it: use `guarded` in
  `capi.cpp`.
- New targets of ours call `mym_configure_target`.
- The version is set only in the top-level `CMakeLists.txt`.
- Windows and macOS are supported targets. Keep platform-specific code isolated:
  in `src/core/host`, one implementation per host.
- A test cites the requirement it checks, by identifier, in its name or a
  comment beside it. `scripts/requirement_coverage.py --check` must pass: a
  new requirement needs a test, or a row in the traceability table of
  `docs/spec/verification.md` that says why it has none yet.
- A word is classified as an instruction only by the decoder. A new
  instruction is a row of the table in `src/core/decode.hpp` and a case in the
  interpreter; nothing else looks at opcode bits to tell what an instruction
  is.
- The loop in `Hart::run` makes no call except to its slow paths. An
  instruction that needs a call, or enough work to crowd the loop's registers,
  goes in `Hart::execute_slow`. Nothing the loop holds in a local may be
  needed after a call: it reads `pc` and `clock` back from the hart.
- Guest time comes only from retired instructions. Never read the host clock or
  any other host state that varies between runs on the guest's behalf.
- Every guest-chosen address is checked against the memory map (`Bus`) before
  it becomes a host address. Virtual addresses are translated only in
  `src/core/mmu.cpp`.
- Code that changes `privilege`, `mstatus`, `satp` or a PMP register of a hart
  other than through `csr_write` calls `Hart::context_changed` afterwards.
- The SBI (`src/core/sbi.cpp`) keeps no state of its own (BEH-SBI-007): what a
  call changes belongs to the hart or to a device. It implements what Linux
  needs on this machine; an extension it lacks is reported absent, never
  half-answered. It is entered only from the `ecall` case of
  `Hart::execute_slow`.
- Unit tests must not assert the best-effort parts of floating point
  (BEH-FP-005): flags from arithmetic, NaN payloads, non-default rounding of
  arithmetic.
- The tiers must not be told apart (BEH-DET-001). What the JIT does itself it
  does as the interpreter does, and a test compares the two: a new operation
  of the IR (`src/core/jit/ir.hpp`) is added to the tier-equivalence tests in
  `tests/jit_test.cpp`. What it does not do itself it has the interpreter's
  own code do (`Hart::execute_one`, `Hart::compute_fp`), never a copy.
- Compiled code is entered only through `Hart::run`, and leaves with the
  hart's state complete. Anything an instruction can do that compiled code
  must not run on through (a trap, the stop point moved, a TLB flush, a
  changed translation context, retired code) is noticed in
  `Hart::interpret_for_compiled`: a new such thing is added there.
- Both tiers use the software TLBs identically (IMP-MEM-009): a fast path
  added to one is added to the other, and nothing fills, flushes or changes a
  TLB entry for one tier's sake alone.
- Whatever writes guest RAM other than a hart's own store calls
  `Hart::note_write` first, so that code compiled from it is retired, and
  keeps what that returns until the write is done, so that no code is
  compiled from the memory meanwhile.
- While a slice runs, only a hart's own thread touches its state, apart from
  the fields of `HartState` that are atomic (IMP-THR-006). What another hart,
  a device or the SBI wants of a hart it posts (`Hart::post`), and the hart
  acts in `Machine::apply_posted`: a new such thing is a bit of `post`
  (ADR-0009). Nothing posted is left for a snapshot to find: `Machine::settle`
  does it when the slice ends.
- A hart waits for other harts only in `Machine::run_hart`, between
  instructions and outside compiled code (`bring_together`, `sleep_until`),
  and holds no lock of the JIT or of a device while it does.
- The JIT's tables (`src/core/jit/jit.hpp`) are read and written only under
  its lock, by any hart. What needs every hart to have done something first
  (compiling from a page, discarding the cache) asks for a sync, which the
  machine carries out; it is never done under a running hart.
- Unit tests of several harts share guest memory through atomic instructions
  only, so that the thread sanitizer reports mym's races and not the guest's.
- State that decides what a guest does next is in the snapshot: a field added
  to a hart, a device or the machine is added to its `save` and `load`
  (`src/core/snapshot.hpp` has the format), `snapshot::format_version` is
  raised, and if a frontend can see it, it is added to `Machine::digest` too.
  What is derived, or only decides how fast a guest runs, stays out.
- A snapshot is untrusted. `load` checks every value it reads against what
  the hart or device could hold before it is used (IMP-SNAP-004), and reads
  only through `SnapshotReader`.
- A virtio device is a `VirtioModel` in a slot of the transport
  (`src/core/devices/virtio.cpp`), which alone reads a queue, follows a
  descriptor and announces what the device will write to RAM (IMP-VIO-001 to
  003). A model is handed buffers that were checked, and adds nothing to the
  path of an instruction but the store that notifies it (BEH-DEV-065).
- The guest never changes a disk file (BEH-DEV-061): its writes go to the
  delta, and `Disk::commit` is the one place a disk file is written. A write
  happens whole or not at all.
- A container run is an ordinary machine with ordinary disks: everything of
  containers is in the command line and in the guest (`guest/container`),
  and nothing of them in the core, the C API or the control protocol
  (ADR-0012). The init is built with no C library, and what it and `mym`
  agree on (the settings file, the word it says when it is ready) is said in
  `guest/container/init.c` and `src/cli/container_run.hpp` both.
- A failure of the host under a device is never shown to the guest
  (BEH-DEV-067): the model reports it, and the slice ends with the host
  error.
- Only `src/core/jit/backend_<architecture>.cpp` includes asmjit or knows a
  host instruction. The assembler library's allocator, Builder and Compiler
  are not used (ADR-0007).
