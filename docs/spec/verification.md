# Verification

How mym is shown to meet [`behaviour.md`](behaviour.md),
[`interface.md`](interface.md) and [`implementation.md`](implementation.md).
Conventions are those of `behaviour.md`.

## Pillars

| Pillar | What it is | Where it runs |
|---|---|---|
| 1. Unit tests | googletest cases in `mymtest` | Every change, every host |
| 2. Upstream ISA suites | riscv-tests and riscv-arch-test | Every change, every host |
| 3. Differential tests | Per-instruction comparison with the **reference simulator** | Every change, every host |
| 4. Tier equivalence and fuzzing | Interpreter against JIT, on fixed and random programs | Every change; long fuzz runs scheduled |
| 5. System tests | **Test kernel**, Linux boot, multi-hart stress | Every change (test kernel), scheduled (the rest) |

Benchmarks are a sixth activity, tracked but not a gate.

## Traceability

- **VER-TRACE-001** Every test that checks a requirement cites its identifier,
  in the test name or a comment beside it.
- **VER-TRACE-002** The table below assigns every requirement group to the
  pillars that must cover it. A requirement with no citing test in an assigned
  pillar is a gap, and a script that lists such gaps is part of milestone 1.
- **VER-TRACE-003** A requirement that cannot be tested automatically is marked
  "review" here, with the reason.
- **VER-TRACE-004** A requirement that a later milestone implements is marked
  "from milestone N" here, and is not a gap until that milestone is
  implemented. A row that names requirements one by one overrides the row for
  their group. CI fails on a gap, on a requirement that is in no row, and on a
  test that cites a requirement that does not exist.

| Requirements | Pillars | Notes |
|---|---|---|
| BEH-ISA | 2, 3, 4 | |
| BEH-ARCH | 1, 2, 3 | |
| BEH-FP-001 to 004 | 1, 2, 3, 4 | |
| BEH-FP-005 | none | Best effort; must never be asserted (VER-FP-001). |
| BEH-ATOM | 1, 2, 5 | Concurrency by machines of several harts in the unit tests, and by Linux on several. |
| BEH-DET-001 | 1, 4 | The digests of every tier policy are compared. |
| BEH-DET-002, 003 | 1, 5 | Repeat-run and cross-host comparison (VER-DET-001). |
| BEH-DET-004 | review | Interleaving cannot be asserted; per-hart behaviour is covered by 3 and 4. |
| BEH-TIME, BEH-RUN | 1, 4 | |
| BEH-BOOT | 1, 5 | |
| BEH-SBI | 1, 5 | Each call by a kernel of a few instructions; all of it together by the Linux boot. |
| BEH-MEM, BEH-DEV | 1, 5 | |
| BEH-SEC | 4, review | Fuzzing plus review of every guest-controlled host access. |
| INT-GEN, INT-CFG, INT-OP, INT-RUN, INT-DEV | 1 | |
| INT-DBG | 1, 4 | |
| INT-SNAP | 1, 4 | Snapshot round trips compared by state digest. |
| INT-C | 1 | Includes the existing C99 header test. |
| INT-PROTO, INT-CLI | 1, 5 | Protocol tests drive a real `mym serve` child. |
| IMP-GEN, IMP-PROC | review | Build rules and CI enforce the linking rules. |
| IMP-SEAM, IMP-INT, IMP-MEM | 1, 3, 4 | |
| IMP-TRACE | 1, 3 | The differential tests consume the trace. |
| IMP-JIT, IMP-INV | 1, 4, 5 | |
| IMP-THR | 1, 5 | Run under a thread sanitizer build. |
| IMP-SNAP | 1 | |
| BEH-ATOM-004 | 5 | A memory model only shows between harts: Linux on several. |
| BEH-TIME-007 | 1, 5 | |
| BEH-DEV-040 to 052 | 1, 5 from milestone 5 | The framebuffer and the input device. |
| BEH-DEV-060 to 073 | 1, 4, 5 from milestone 5 | The disks and the virtio transport: as a guest drives them in the unit tests, hostile queues by a fuzzing target, and a disk that Linux mounts and writes. |
| INT-CFG-005, INT-DISK, INT-SNAP-006, 007, INT-CLI-007 | 1, 5 from milestone 5 | The disks, from outside the machine. |
| IMP-VIO, IMP-DISK | 1, 4 from milestone 5 | |
| INT-DISK-002 | review | A host that fails to write a file it opened for writing cannot be arranged in a test on every host. The code that reports it is a few lines of `Disk::commit`. |
| INT-CTR, INT-CLI-008, 009 | 1, 5 | Container runs, which are no milestone's: the reading of an image and the settings of a run in the unit tests, a run itself in the container test (VER-SYS-005). |
| IMP-CTR | 1, 4 | |
| IMP-CTR-004 | 5 | The init is what the container test runs every image on. |
| INT-DEV-003, INT-PROTO-008 | 1, 5 from milestone 5 | The framebuffer. |
| INT-CFG-004 | 1, 4 | The digests of every tier policy are compared. |
| INT-C-003 | 1 | Where the host says how many threads a process has. |
| IMP-SEAM-002 | 1, 4 | |
| IMP-JIT-012 | 1 | On the hosts of CI that have no backend. |
| IMP-JIT-005 | review | A permission, which the JIT does not use. |
| IMP-JIT-023 | 1, 5 | Between harts: machines of several in the unit tests, and Linux on several. |
| INT-GEN-003, INT-DBG-006, INT-C-002 | review | Each says what mym does not promise or contain, or what a caller must not do. |
| IMP-INT-002, IMP-INT-003 | review | An ordering of the work and a permission. |

## Pillar 1: unit tests

- **VER-UNIT-001** `mymtest` is run directly, never through ctest, and needs no
  RISC-V toolchain. Guest programs it uses are instruction words written in the
  test source.
- **VER-UNIT-002** Unit tests may link `mymcore` and test its parts directly:
  decoder, instruction semantics, software TLB and page walks, PMP, each device
  model, the device-tree generator, the ELF loader, the snapshot format, and the
  control-protocol codec. They link `mymcontainer` as well, and test the
  reading of container images with layouts, archives and compressed streams
  that the tests write themselves, and a root disk with a reader of their
  own; `tests/cli_test.py` also has `fsck.erofs` judge one where it is
  installed, which it is in CI on Linux. A virtio device is tested as a driver uses it:
  through its registers, with a queue the test lays out in guest RAM, and a
  disk file the test writes to the host's temporary directory.
- **VER-UNIT-003** Every C API function has tests for its success path and for
  each documented failure, including null and out-of-range arguments.
- **VER-UNIT-004** Tests pass under the address and undefined-behaviour
  sanitizer preset, and the threaded parts under a thread sanitizer preset.
- **VER-UNIT-005** The command line is tested against a real `mym` executable
  by `tests/cli_test.py`, with guest programs assembled from instruction words
  in the script.
- **VER-UNIT-006** The whole of `mymtest` runs in about a second in a debug
  build, so that it can be run after every change.

## Pillar 2: upstream ISA suites

- **VER-SUITE-001** riscv-tests `isa/` is run unmodified for every implemented
  extension it covers, in its `p` environment and, for the suites that run in
  user mode, also in its `v` environment, which puts each test under Sv39
  paging with a small supervisor. Of the half-precision suite only the test
  that stays within Zfhmin is run.
- **VER-SUITE-002** riscv-arch-test is run unmodified for the unprivileged and
  privileged tests of every implemented extension, including the Zicfilp set.
  Expected results come from the suite's own reference flow configured to match
  mym's implementation-defined choices. That configuration, and how to
  generate and run the tests, is in `tests/guest/act`. Generating the tests
  needs the Sail model and is slow, so CI generates them only when a pin or
  that configuration changes, and otherwise runs the ones it kept.
- **VER-SUITE-003** A test excluded from either suite is listed in the
  repository with the requirement that justifies it, in
  `tests/guest/exclusions.txt` and `tests/guest/act/exclusions.txt`, or, where
  only hosts of one architecture fail it, `tests/guest/act/exclusions-aarch64.txt`. The only lasting exclusions expected are tests
  that assert BEH-FP-005 items. A test of something a later milestone
  implements is listed there too, and is removed from the list by that
  milestone.
- **VER-SUITE-004** Both suites are pinned to a commit. Updating a pin is its own
  change.
- **VER-SUITE-005** Each suite runs under every tier policy available on the
  host. Both runners take the policy as an option.

## Pillar 3: differential tests

- **VER-DIFF-001** The reference simulator is unpatched Spike, pinned to a
  commit and configured with mym's ISA string, memory map and reset state. The
  pin is `tests/guest/spike.pin` and the configuration is in
  `tests/guest/run_guest_tests.py`.
- **VER-DIFF-002** A differential test runs the same guest program on Spike and
  on a one-hart mym machine, and compares the two traces record by record:
  program counter, instruction, privilege mode, and every integer register, CSR
  and memory change. The first difference fails the test and is reported with
  its retired-instruction count. `mymharness` steps mym with its trace on
  alongside Spike's commit log. For each retired instruction it compares the
  trace record's program counter, instruction bits and privilege mode with
  Spike's, checks that the record reports no change Spike did not log, and
  compares every register, CSR and memory value Spike logged with the
  machine's. Spike logs nothing for a trap, so a trap's effects are compared
  when the handler reads them.
- **VER-DIFF-003** Floating-point register values and `fflags` are compared only
  for instructions covered by BEH-FP-001 to BEH-FP-003. For the rest, mym takes
  on Spike's value so that the two machines stay in step.
- **VER-DIFF-004** CSRs whose values are implementation-defined and differ
  legitimately (identification registers, counters mym reads as zero) are
  excluded by an explicit list in the repository, `tests/guest/ignored_csrs.txt`.
  A guest that reads one is given Spike's value.
- **VER-DIFF-005** The corpus is the upstream suites' programs, the test kernel,
  and programs written for cases the suites miss. Device behaviour is outside
  differential testing unless Spike models the same device.

## Pillar 4: tier equivalence and fuzzing

- **VER-TIER-001** **Tier equivalence**: every program in the differential
  corpus is run on a one-hart machine under `interpreter-only` and under
  `jit-forced`, and the **state digest** at every slice boundary, with
  everything the guest printed, must be the same under both
  ([ADR-0006](../adr/0006-tiers-are-compared-by-state-digest.md)). Nothing is
  left out of the comparison: floating-point values are part of it, since both
  tiers use the same host operations (IMP-JIT-013). The trace is not what is
  compared, because tracing runs a hart an instruction at a time
  (IMP-TRACE-001).
- **VER-TIER-002** The same comparison is made under `auto` with the compilation
  threshold set low. In both, the slices are of varied and deliberately awkward
  lengths, with single steps among them, so that tier switches and budget
  expiry fall inside regions. The lengths come from a generator started by a
  seed, so that a run that fails repeats exactly, and printing each boundary's
  digest finds the first that differs.

`mymharness digest` makes such a run and prints its digest, and
`tests/guest/run_guest_tests.py` compares the digests of every guest program
between the tier policies the build has, which `mymharness tiers` lists. Under
`auto` it has the JIT compile a region the first time execution arrives at
it. `mymtest` makes the same comparison on programs written for what the
suites do not reach: a block cut by a slice at every instruction, a trap in
the middle of a block, code that overwrites itself, code run in several
translation contexts, a guest that changes a page table and does not flush,
and a code cache too small for the program.

- **VER-TIER-003** A generator produces random valid-and-invalid instruction
  sequences, including self-modifying code, traps, and indirect jumps to
  unaligned and mid-instruction targets. Each is checked for tier equivalence
  and, where Spike can run it, differentially.
  As built: the generator is `tests/random_program.hpp`. `mymharness random`
  runs the programs of a range of seeds under every tier policy and compares
  their state digests, on every change and every host; `mymtest` runs a few;
  and a fuzzing target lets a fuzzer choose the program. They are not yet run
  on Spike.
- **VER-FUZZ-001** Coverage-guided fuzzing targets, built with sanitizers: the
  instruction decoder, the JIT front end, the ELF loader, the snapshot reader,
  the control-protocol decoder, a virtio queue as a hostile driver would
  leave it, and the readers of container images. A crash, hang or sanitizer report is a
  failure (BEH-SEC-001, BEH-SEC-002).
  As built: `tests/fuzz` has the targets for the decoder, the ELF loader and
  the control-protocol decoder, one that runs its input as a guest, and one
  that makes a program of its input and compares the tier policies on it,
  which is how the JIT's front end, backend and runtime are fuzzed. They are
  built by the `fuzz` preset and run by the scheduled job. `fuzz_virtio`
  is the hostile driver: its input is register writes and stores to the
  memory a disk's queue is in. `fuzz_container` reads its input as JSON and
  as a layer, plain or compressed, applies it to a tree and lays out a file
  system of it.
- **VER-FUZZ-002** Every failure found by a generator or fuzzer is reduced and
  added to the fixed corpus before its fix is merged.

## Pillar 5: system tests

- **VER-SYS-001** The test kernel is a small guest in this repository that
  exercises S and U modes, Sv39, PMP, trap delegation, timer and external
  interrupts, and the UART, and reports pass or fail through the power and reset
  device. It runs on every change under every tier policy. It is
  `tests/guest/kernel`, built and run with the other guest programs.
- **VER-SYS-002** The Linux boot test builds stock OpenSBI and a stock Linux
  kernel, pinned to release tags, with no source patches, boots to a shell from
  an initramfs, runs a fixed script, and powers off with exit code 0. It boots
  the one kernel twice: under OpenSBI (BEH-BOOT-005), and with no firmware
  (BEH-BOOT-010), where the script also checks what the kernel found of mym's
  SBI and reboots through it. Both boots are handed an initrd and a command
  line, which the script looks for from inside the guest. It also confirms
  that the framebuffer and input drivers bind once those devices exist. Each
  boot is given a disk with an ext4 file system: the script mounts it, reads
  a file from it and writes another, finds what it wrote after a reboot,
  and, after the power-off has committed the disk, in the disk file, which a
  further boot mounts read-only. A boot that does not commit must leave the
  file as it was. The pins, the build
  and the test are in `tests/guest/linux`.
- **VER-SYS-003** The multi-hart stress test runs guest programs built from
  compiler-generated atomics, mutexes and lock-free counters across several
  harts and checks their invariants (BEH-ATOM-001 to 004). It runs many times
  per change, since a single pass proves little.
- **VER-SYS-004** Machine-process tests start `mym serve`, drive it through the
  control protocol, and include malformed frames, a closed pipe, and a stop
  request during a run. They are `tests/serve_test.py`. The same request
  handling is also driven directly, and with random requests, by `mymtest`.

- **VER-SYS-005** The container test runs a container image with `mym run
  --container` and checks what its command printed, its exit code, that its
  environment, working directory and user were as the image says, and that
  a volume kept what was written to it. The image is an OCI image layout
  that a script in the repository assembles from a static guest program of
  ours, so that the test needs no container tooling and no registry, and is
  the same on every host. It is `tests/guest/container`; the kernel, the
  init and the program are built by `guest/container/build.py`, once, on
  Linux, and every host of the scheduled run then runs the same files. It
  also checks that what the command line gives is in place of what the
  image says, that the image's layers are as they should be from inside the
  guest, that what a run writes outside a volume is gone with it, that
  input and output pass byte for byte, and that a root disk is kept and
  used again.

## Determinism

- **VER-DET-001** For a set of integer-only programs, the state digests of a
  one-hart run (VER-TIER-001) must be identical across repeated runs, across
  every tier policy, and across every supported host operating system and
  architecture. The set is every guest program that does not compute in
  floating point: the CI job that builds the guests writes their digests, on
  Linux on x86-64, and every host must reach the same ones. The scheduled job
  compares the digests of the Linux boot and of the integer and memory
  benchmarks between its hosts.
- **VER-DET-002** The same is checked for programs using floating point, with
  digests compared only between hosts of the same architecture.
- **VER-DET-003** A snapshot taken mid-run and restored must reach the same
  final digest as the uninterrupted run. Once there are disks this includes
  a machine with one, whose digest covers what the guest wrote to it
  (IMP-DISK-005).

## Floating point

- **VER-FP-001** No test at any pillar may assert a BEH-FP-005 item. Upstream
  tests that do are excluded under VER-SUITE-003.
- **VER-FP-002** BEH-FP-002 is tested exhaustively at the boundaries: every
  float-to-integer conversion, every static rounding mode, with out-of-range,
  infinite and NaN inputs, on both host architectures.

## Benchmarks

- **VER-PERF-001** A fixed set of guest programs reports guest instructions per
  host second for each tier: an integer workload, a floating-point workload, a
  memory-heavy workload, and the Linux boot. The three workloads are mym's own,
  in `tests/guest/bench`, and each checks its own result, so that a benchmark
  of a machine that computes wrongly fails. `mymharness bench` counts the
  instructions and times the host; the guest sees no host time.
- **VER-PERF-002** Benchmarks run on demand and in a scheduled job, and results
  are recorded over time: the scheduled job shows them in its summary and keeps
  them as an artifact, for each host. They do not gate changes.
- **VER-PERF-003** Targets are set against the interpreter on the same host
  and in the same run, since hosts differ and one host differs from one day to
  the next. Under `auto`, the integer workload runs at eight times the
  interpreter's speed or more, the floating-point workload at three times or
  more, and the memory-heavy workload and the Linux boot no slower than the
  interpreter. The runner reports each ratio. They are tracked, not gates
  (VER-PERF-002).

The baseline, taken when milestone 3's x86-64 backend was finished, with the
whole process held to one performance core of an Intel Core Ultra 7 155H, in
millions of guest instructions per host second:

| Benchmark | Interpreter | `auto` | `jit-forced` |
|---|---:|---:|---:|
| integer | 228 | 2165 | 2127 |
| float | 146 | 619 | 650 |
| memory | 116 | 161 | 163 |
| Linux boot | 124 | 136 | 97 |

The memory-heavy workload is held back by what it measures: nearly every one
of its loads misses the software TLB, and a miss costs much the same in either
tier. The Linux boot is mostly code that runs a few times: under `auto` it is
interpreted until it is worth compiling, while `jit-forced` compiles all of
it before running it and is slower than the interpreter for that. With a
second core for the compilation threads, which is how a machine normally
runs, the boot under `auto` reaches about 200.

## Guest toolchain and CI

- **VER-CI-001** Guest test binaries are built by an opt-in CMake target, on
  Linux only, with Clang and LLD as the cross toolchain, at a version fixed in
  the CI workflow (currently 22). mym's own guest programs write landing pads
  as instruction words, so they need no particular assembler support.
- **VER-CI-002** A Linux CI job builds the guest binaries and the Spike
  reference traces, and another the riscv-arch-test programs, and each
  publishes them as an artifact. The job for every host downloads those
  artifacts, so every host runs identical guest binaries against identical
  reference output.
- **VER-CI-003** CI runs pillars 1 to 4 and the test kernel on every change, on
  Linux, macOS and Windows, on both x86-64 and AArch64 where the CI service
  offers them. A host without a JIT backend runs the interpreter-only subset.
  The hosts are Linux and Windows on both architectures, and macOS on AArch64.
- **VER-CI-006** The kernel and the init of a container run are built by the
  scheduled run as the Linux guest is, and the container test is run with
  them on every supported host, beside the Linux boot.
- **VER-CI-004** The Linux boot, the long fuzzing runs and the benchmarks run on
  a schedule, weekly, and when started by hand. The Linux boot is built once, on
  Linux, and booted on every host of VER-CI-003.
- **VER-CI-005** A milestone is complete when every pillar it names passes on
  every supported host with no excluded test other than those listed under
  VER-SUITE-003 and VER-DIFF-004.
