# mym

RISC-V machine emulator in C++20. Milestones 1 and 2 of 4 are implemented: an
RV64GC interpreter with M, S and U modes, Sv39 and PMP, its first devices, the
C API, `mym run` and `mym serve`. It boots Linux, under OpenSBI (a firmware
boot) or from the kernel alone, by an SBI of its own (a kernel boot,
`src/core/sbi.cpp`). What precedes milestone 3, the JIT, is done too:
`docs/spec/implementation.md` lists it. See `README.md` for the layout and
build presets.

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
address translation or the trace. Without Spike, `run_guest_tests.py --no-diff`
still runs every program. After a change to the decoder or the interpreter's
loop, also run the benchmarks (`tests/guest/bench/run_benchmarks.py`, on a
release build): the loop is measured, and must not get slower. The Linux boot test is in
`tests/guest/linux`; run it after a change to the privileged architecture, a
device, the SBI or how a kernel is loaded.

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
