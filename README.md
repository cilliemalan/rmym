# mym

**My Machine**: a RISC-V machine emulator in C++.

mym emulates one fixed machine: one or more 64-bit RISC-V harts with RAM, a
timer, an interrupt controller, a UART and a power device, at the addresses
of the QEMU `virt` machine. It boots a stock Linux kernel from the kernel file alone, and
stock OpenSBI if firmware is wanted. It is meant to
run inside another program, such as a game, which drives it through a C API or
by running `mym` as a child process. What it must do, and how that is checked,
is specified in [`docs/spec`](docs/spec); the words it uses are in
[`GLOSSARY.md`](GLOSSARY.md), and the decisions behind it in
[`docs/adr`](docs/adr).

## Status

Milestones 1 to 4 of five are implemented (see
[`docs/spec/implementation.md`](docs/spec/implementation.md#milestones)),
except that the JIT of milestone 3 has a backend for x86-64 hosts only so far.
Of milestone 5, the devices of a desktop, the disks are there, and with them
`mym` runs container images:

- An interpreter for RV64GC in M, S and U modes, with Sv39 paging, PMP and
  Sstc, and the bit-manipulation, scalar cryptography, Zfa, Zfhmin, Zcb,
  Zicond, Zicfilp, cache-block and may-be-operation extensions
  ([`docs/spec/behaviour.md`](docs/spec/behaviour.md#instruction-set) has the
  list).
- RAM, CLINT, PLIC, a 16550 UART, and a power and reset device.
- Disks: up to four virtio block devices, each over a raw file of the host.
  What the guest writes is held by the machine and reaches the file only when
  it is committed
  ([ADR-0010](docs/adr/0010-a-disk-is-a-raw-file-and-a-delta.md)).
- ELF and raw image loading, and a generated device tree.
- The C API for lifecycle, running, the UART, inspection, breakpoints and the
  instruction trace; `mym run`; and `mym serve`, which hosts a machine for
  another program over a control protocol.
- Kernel boot: a kernel is started with no firmware, by an SBI built into mym
  ([ADR-0008](docs/adr/0008-kernel-boot-with-a-built-in-sbi.md)).
- `mym image flatten`, which turns an OCI container image for `linux/riscv64`
  into a disk: its layers as one read-only EROFS file system
  ([ADR-0012](docs/adr/0012-a-container-image-is-flattened-into-a-disk.md)).

- A JIT for x86-64 hosts: guest code that runs often is compiled, a region at
  a time, on background threads, and the interpreter runs the rest. Which of
  the two ran an instruction cannot be told from inside the machine or from
  its state, which is tested by comparing state digests between tier policies
  on every guest program and on random ones. On other hosts the interpreter
  runs everything.
- Several harts, up to 64, each on a host thread of its own for the length of
  a slice, sharing the compiled code. A kernel boot starts one and leaves the
  rest for the kernel to start, through the SBI's hart state management, IPI
  and remote fence extensions. A machine of one hart is deterministic; one of
  several is not, since its harts interleave as the host runs them
  ([ADR-0003](docs/adr/0003-harts-run-on-parallel-host-threads.md)).
- Snapshots: the whole state of a machine, taken between slices, from which
  the machine is made again on any host. A machine of one hart then goes on
  exactly as the original would have, which is tested on every guest program
  and on the Linux boot by restoring it every few slices and comparing state
  digests.

A stock Linux kernel boots to a shell in under a second, with stock OpenSBI or
without.
Integer code runs at about nine times the interpreter's speed under the JIT,
and floating-point code at about four times
([`docs/spec/verification.md`](docs/spec/verification.md#benchmarks) has the
figures).

Still to come: an AArch64 backend for the JIT; and the devices a Linux desktop
needs (milestone 5): the framebuffer, input, networking, audio and a real-time
clock. Disks are the first of those devices and are there, and on them `mym`
runs an OCI container image directly
([`docs/design/disks-and-containers.md`](docs/design/disks-and-containers.md)).

## Building

You need CMake 3.25 or later, Ninja and a C++20 compiler. The first configure
downloads googletest unless it is already installed, and, on an x86-64 host,
asmjit, which the JIT assembles with. `-DMYM_JIT=OFF` builds without the JIT.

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
| `tsan` | Debug with the thread sanitizer (GCC/Clang) |
| `fuzz` | The fuzzing targets, with Clang and the sanitizers |
| `msvc` | Debug with MSVC, from a Visual Studio developer prompt |

To use another compiler, set `CC` and `CXX` when first configuring.

## Running a guest

```sh
./build/release/bin/mym run program.elf
```

`mym run` loads the images into a machine, connects the guest's UART to
standard input and output, and runs until the guest powers off. It exits with
the guest's exit code, or with 125 if mym itself fails. `mym --help` lists the
options, among them `--tier`, which chooses between the interpreter, the JIT
for everything, and the default of compiling what runs often.

A guest is built for mym, not for another machine: it is linked to run from
`0x8000_0000`, starts in M-mode with the hart id in `a0` and the address of the
device tree in `a1`, and powers off by writing `0x5555` to `0x0010_0000`.
[`docs/spec/behaviour.md`](docs/spec/behaviour.md) has the memory map and the
rest.

### Linux

To run Linux, give it a kernel: the uncompressed `Image` file a RISC-V kernel
build produces.

```sh
./build/release/bin/mym run --kernel Image
./build/release/bin/mym run --kernel Image --initrd rootfs.cpio --append "console=ttyS0"
```

This is a **kernel boot**. mym places the kernel where its header asks,
starts it in S-mode, and answers its SBI calls itself, so there is no firmware
to build and no address to give. `--initrd` and `--append` hand over an
initial RAM disk and a command line through the device tree. `--harts` gives
the machine more than one hart. The kernel must be configured for this
machine: the 8250 console, the PLIC and the Sstc or SBI timer, and SMP if it
is to use more than one hart. [`tests/guest/linux`](tests/guest/linux/README.md) builds
such a kernel, with a busybox shell in it, from pinned releases, and is the
example to start from.

`--disk` gives the machine a disk: a raw file, which the guest finds as
`/dev/vda`, and the next as `/dev/vdb`.

```sh
./build/release/bin/mym run --kernel Image --disk root.img
./build/release/bin/mym run --kernel Image --disk root.img,ro --disk data.img,commit
```

The guest never writes the file itself. What it writes is kept in memory, up
to `--disk-capacity` (1 GiB unless said), and is gone when `mym` exits; with
`,commit` it is written into the file when the guest powers off, and with
`,ro` the guest cannot write to the disk at all. A file in another format is
converted first, for instance with `qemu-img convert -O raw`. The kernel
needs the virtio-mmio transport and the virtio block driver.

### Container images

`mym run --container` runs an OCI container image for `linux/riscv64` in a
machine of its own: the machine is the container.

```sh
mym run --container image.tar
mym run --container image.tar --env MODE=test --volume data.img:/data -- /bin/app --flag
```

The image is an OCI image layout on this host, a directory or a tar archive
of one, such as `skopeo copy docker://... oci-archive:image.tar` writes; mym
fetches nothing. Its layers become one read-only disk, kept in a cache for
the next run; a kernel is booted on it; and the image's command is the one
thing that runs, with the console as its input and output. `mym` exits with
its exit code. What the command writes is gone with the machine, but for
what it writes to a volume: a raw file holding an ext4 file system, mounted
where `--volume` says. There is no network yet.

The kernel and the small init that a container run boots are not shipped
with mym. [`guest/container`](guest/container/README.md) builds them, and
says how a run finds them.

mym has no firmware of its own. A guest that brings its own, or that is
firmware, is a **firmware boot**: every image is the guest's, and the first
starts in M-mode. Linux under stock OpenSBI is booted that way:

```sh
./build/release/bin/mym run fw_jump.elf --raw 0x80200000=Image
```

## Using it from another program

```cmake
add_subdirectory(mym)
target_link_libraries(app PRIVATE mym::mym)
```

```c
#include <mym/mym.h>

mym_machine *machine;
mym_machine_create(NULL, &machine);
mym_machine_load_kernel(machine, image_bytes, image_size);   /* or mym_machine_load_elf */

mym_run_result result;
do {
    mym_machine_run(machine, 100000, &result);   /* 10 ms of guest time */
    /* collect UART output, supply input ... */
} while (result.reason != MYM_STOP_POWER_OFF);

mym_machine_destroy(machine);
```

[`include/mym/mym.h`](include/mym/mym.h) documents every function. The C ABI is
not stable before version 1.0.

A program that would rather keep the machine in another process starts
`mym serve` and sends it the same operations as frames on its standard input.
[`docs/spec/interface.md`](docs/spec/interface.md#control-protocol) specifies
the protocol, and [`tests/serve_test.py`](tests/serve_test.py) is a small
client.

## Testing

| What | How |
|---|---|
| Unit tests | `./build/debug/bin/mymtest` |
| Command line | `python3 tests/cli_test.py build/debug/bin/mym` |
| Machine process | `python3 tests/serve_test.py build/debug/bin/mym` |
| Upstream ISA suite, differential tests against Spike, state digests, test kernel | see below |
| riscv-arch-test | see [`tests/guest/act`](tests/guest/act/README.md) |
| Linux boot | see [`tests/guest/linux`](tests/guest/linux/README.md) |
| Random programs under every tier policy | `./build/release/bin/mymharness random --seeds 1000` |
| Fuzzing | `cmake --preset fuzz && cmake --build --preset fuzz`, then see [`tests/fuzz`](tests/fuzz/CMakeLists.txt) |
| Benchmarks | `cmake --build --preset release --target mym-benchmarks`, with the guest tests configured |
| Requirements no test cites | `python3 scripts/requirement_coverage.py` |

The guest tests build the upstream riscv-tests suite, mym's own guest
programs and its test kernel, run each on mym, and compare every retired
instruction with a log written by Spike. Each is also run in slices of awkward
lengths, and a digest of the machine's state at every slice boundary compared
between the tier policies the build has and with the digests that CI's Linux
job wrote, which is how hosts are compared. They need Clang and LLD 22 or later for RISC-V, and a Spike
built from the commit in `tests/guest/spike.pin`:

```sh
cmake --preset release -DMYM_GUEST_TESTS=ON -DMYM_GUEST_CC=clang-22 -DMYM_SPIKE=/path/to/spike
cmake --build --preset release --target mym-guest-tests
```

Tests that are not run, or not compared, are listed with their reasons in
[`tests/guest/exclusions.txt`](tests/guest/exclusions.txt), and for
riscv-arch-test in [`tests/guest/act/exclusions.txt`](tests/guest/act/exclusions.txt).

## Layout

| Component | Source | Output on Linux |
|---|---|---|
| Core functionality, private static library | `src/core` | `libmymcore.a` |
| C interface, shared library | `src/capi`, `include/mym/mym.h` | `libmym.so` |
| Command-line program, uses the shared library | `src/cli` | `mym` |
| Unit tests (googletest) | `tests` | `mymtest` |
| Guest test runner | `tests/tools` | `mymharness` |
| Guest test programs, the test kernel, scripts and exclusion lists | `tests/guest` | |

## License

mym is under the [MIT license](LICENSE). `rvmodel_macros.h`, `link.ld` and
`sail.json` in `tests/guest/act/mym-rv64` are derived from riscv-arch-test and
remain under its [BSD 3-Clause license](tests/guest/act/COPYING.BSD).
