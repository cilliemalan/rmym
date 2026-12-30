# mym

RISC-V machine emulator in C++20. Milestone 1 of 4 is implemented: an M-mode
RV64GC interpreter with its first devices, the C API and `mym run`. See
`README.md` for the layout and build presets.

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
python3 scripts/requirement_coverage.py                 # requirements no test cites
git ls-files '*.cpp' '*.hpp' '*.h' '*.c' | xargs clang-format -i
git ls-files '*.cpp' | xargs clang-tidy -p build/debug
```

Run `mymtest` directly. ctest is deliberately not used.

The guest tests (upstream riscv-tests, and every instruction compared with
Spike) need a RISC-V Clang and a pinned Spike; `README.md` says how to run
them. Run them after any change to the interpreter, CSRs or traps.

## Rules

- Always work on `main`: commit directly to it. Do not create feature branches or
  pull requests.
- `mym` uses only `include/mym/mym.h`. Never link it to `mymcore`.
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
  comment beside it.
- Guest time comes only from retired instructions. Never read the host clock or
  any other host state that varies between runs on the guest's behalf.
- Every guest-chosen address is checked against the memory map (`Bus`) before
  it becomes a host address.
- Unit tests must not assert the best-effort parts of floating point
  (BEH-FP-005): flags from arithmetic, NaN payloads, non-default rounding of
  arithmetic.
