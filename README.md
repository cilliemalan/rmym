# mym

**My Machine**: a RISC-V machine emulator in C++. Everything is a stub for now;
no emulation is implemented yet.

## Building

You need CMake 3.25 or later, Ninja and a C++20 compiler. The first configure
downloads googletest unless it is already installed.

```sh
cmake --preset debug
cmake --build --preset debug

./build/debug/bin/mymtest
./build/debug/bin/mym --version
```

| Preset | Use |
|---|---|
| `debug` | Everyday development |
| `release` | Optimised build |
| `asan` | Debug with address and undefined-behaviour sanitizers (GCC/Clang) |
| `msvc` | Debug with MSVC, from a Visual Studio developer prompt |

To use another compiler, set `CC` and `CXX` when first configuring.

## Layout

| Component | Source | Output on Linux |
|---|---|---|
| Core functionality, private static library | `src/core` | `libmymcore.a` |
| C interface, shared library | `src/capi`, `include/mym/mym.h` | `libmym.so` |
| Command-line program, uses the shared library | `src/cli` | `mym` |
| Unit tests (googletest) | `tests` | `mymtest` |

## Using it from another CMake project

```cmake
add_subdirectory(mym)
target_link_libraries(app PRIVATE mym::mym)
```

The C ABI is not stable before version 1.0.
