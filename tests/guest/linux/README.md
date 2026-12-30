# Linux boot test

Stock OpenSBI and a stock Linux kernel, with no source patches, boot on mym to
a busybox shell from an initramfs, run a fixed script, and power off with exit
code 0 (VER-SYS-002, BEH-BOOT-005).

| Pinned | Version |
|---|---|
| OpenSBI | 1.9 |
| Linux | 6.18.71 |
| Alpine Linux mini root file system (busybox and musl) | 3.25.1 |
| Compiler | LLVM/Clang 22 with the RISC-V backend and `ld.lld` |

`build_linux.py` holds the download addresses and SHA-256 hashes.

## Build

Needs Clang and LLD 22, `make`, `flex`, `bison`, `bc` and `curl`. No RISC-V
GCC, and no root.

```sh
python3 tests/guest/linux/build_linux.py --work /path/to/scratch --out /path/to/out
```

This writes `fw_jump.elf` and `Image` to the output directory. The first build
downloads about 160 MB and takes about three minutes on 22 cores; later ones
repeat only what changed.

- OpenSBI is the `generic` platform's `fw_jump` firmware, linked at
  `0x8000_0000`. It jumps to the kernel at `0x8020_0000` and first moves the
  device tree from the end of RAM, where mym puts it, to `0x8220_0000`,
  because it grows the tree while editing it. Those addresses are build
  options of OpenSBI.
- The kernel is `allnoconfig` plus `linux.config`: one hart, the 8250 console,
  the PLIC, the SBI and Sstc timers, the syscon power-off, and little else,
  so that it is small and boots quickly. The build fails if any line of
  `linux.config` does not survive into the final configuration.
- The initramfs is built into the kernel, since mym's device tree names no
  initrd: busybox and musl from Alpine, the applet links, `/dev/console`, and
  an `/init` that mounts the usual file systems and starts a shell.

## Run

```sh
cmake --build --preset release
python3 tests/guest/linux/boot_test.py build/release/bin/mym /path/to/out/fw_jump.elf /path/to/out/Image
```

The test starts `mym run fw_jump.elf --raw 0x80200000=Image`, waits for the
shell prompt, runs a fixed list of commands and checks what each prints, then
powers the machine off and expects exit status 0. It takes under a second.
`--show-console` prints the guest's console.

To use the shell yourself:

```sh
build/release/bin/mym run /path/to/out/fw_jump.elf --raw 0x80200000=/path/to/out/Image
```

It is run on a schedule rather than on every change (VER-CI-004), because of
the build it needs: `.github/workflows/scheduled.yml` builds the two files once
a week on Linux, or when started by hand, and boots them on every supported
host.
