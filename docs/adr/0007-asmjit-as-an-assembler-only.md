# asmjit is the assembler library, and is used as an assembler only

The JIT needs machine code emitted for x86-64 and AArch64, on Linux, macOS and Windows, with GCC, Clang and MSVC. asmjit covers both architectures in one library with one way of working, under the zlib licence, and needs C++20, which mym already does. The alternative with comparable reach, xbyak with xbyak_aarch64, is two libraries with two interfaces.

Three things were unproven: that it builds with MSVC for Windows on AArch64, that it builds with GCC on AArch64 Linux, and that it is clean under mym's warning flags, since its own CI covers the first only with a newer Visual Studio, the second not at all, and does not treat warnings as errors. A trial settled them: commit `dffe1b42b876b15014b0c4b5fb54b125e331ebdb`, fetched by its archive (SHA-256 `6c98c6cebb60df85ab5d99c5b953e9eac6a734d5bb345f4d164d90cf369157fa`), built as a static library with its headers as system headers, assembled a function and ran it from memory the trial owned, on all eight hosts of CI, including under the address and thread sanitizers.

We use only its assembler. It is built with `ASMJIT_STATIC`, `ASMJIT_NO_JIT`, `ASMJIT_NO_BUILDER`, `ASMJIT_NO_COMPILER`, `ASMJIT_NO_UJIT` and `ASMJIT_NO_FOREIGN`:

- **No allocator.** Executable memory is mym's, behind its own host interface. The code cache is one block of a fixed size that is discarded whole, which a general allocator is more than is needed for, and asmjit's own source doubts its dual mapping on Windows on AArch64. Code is assembled into a `CodeHolder` and then relocated and copied into mym's memory.
- **No `Compiler`.** mym lowers guest instructions to its own intermediate representation and allocates host registers itself. What asmjit's register allocator produces can change from one commit to the next, and the code mym generates should not.

## Consequences

asmjit has no releases and supports only its newest commit, and its interface changes every month or two. The pin is a commit, and moving it is a change of its own that may need porting; because only the assembler is used, the surface that can break is small.

mym writes a register allocator. A JIT that compiles a region at a time, with guest registers that live in the hart's state between regions, can keep it simple.

The trial was removed once it had answered. The first backend starts from the configuration above.
