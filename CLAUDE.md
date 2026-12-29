# mym

RISC-V machine emulator in C++20, currently stubs only. See `README.md` for the
layout and build presets.

## Commands

```sh
cmake --preset debug && cmake --build --preset debug
./build/debug/bin/mymtest                               # all tests
./build/debug/bin/mymtest --gtest_filter='CApi.*'       # some tests
git ls-files '*.cpp' '*.hpp' '*.h' '*.c' | xargs clang-format -i
git ls-files '*.cpp' | xargs clang-tidy -p build/debug
```

Run `mymtest` directly. ctest is deliberately not used.

## Rules

- `mym` uses only `include/mym/mym.h`. Never link it to `mymcore`.
- `mymtest` compiles `src/capi/capi.cpp` in and links `mymcore`. Never link it to
  `libmym` as well: that puts two copies of the core in one process. New C API
  source files must be added to both `src/capi` and `tests`.
- `mym.h` stays valid C99. Exceptions must not cross it: use `guarded` in
  `capi.cpp`.
- New targets of ours call `mym_configure_target`.
- The version is set only in the top-level `CMakeLists.txt`.
- Windows and macOS are supported targets. Keep platform-specific code isolated.
