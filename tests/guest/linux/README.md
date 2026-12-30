# Linux boot test

A stock Linux kernel, with no source patches, boots on mym to a busybox shell
from an initramfs, runs a fixed script, and powers off with exit code 0
(VER-SYS-002). The one kernel is booted with no firmware, by mym itself (a
kernel boot, BEH-BOOT-010), and under stock OpenSBI (a firmware boot,
BEH-BOOT-005), each on one hart and on four.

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

This writes `Image`, `fw_jump.elf`, `initrd.cpio` and `disk.img` to the output
directory. The last needs `mke2fs`, of e2fsprogs.
The first build downloads about 160 MB and takes about three minutes on 22
cores; later ones repeat only what changed.

- OpenSBI is the `generic` platform's `fw_jump` firmware, linked at
  `0x8000_0000`. It jumps to the kernel at `0x8020_0000` and first moves the
  device tree from the end of RAM, where mym puts it, to `0x8220_0000`,
  because it grows the tree while editing it. Those addresses are build
  options of OpenSBI. Only the firmware boot uses it.
- The kernel is `allnoconfig` plus `linux.config`: SMP for up to eight harts,
  the 8250 console, the PLIC, the SBI and Sstc timers, the syscon power-off,
  the virtio block device with ext4, and little else, so that it is small
  and boots quickly. The build fails if any line of
  `linux.config` does not survive into the final configuration.
- The initramfs is built into the kernel, so that the kernel file alone
  boots to a shell: busybox and musl from Alpine, the applet links,
  `/dev/console`, and an `/init` that mounts the usual file systems and starts
  a shell.
- `disk.img` is a disk file of 8 MiB with an ext4 file system holding one
  file. Each boot is given a copy of it with `--disk`; the script mounts it,
  reads the file and writes another. The kernel boot's copy is committed at
  the power-off, and a further, short boot then finds what was written in
  the file.
- `initrd.cpio` is a second initramfs of one small file. The test hands it
  over with `--initrd`, the kernel unpacks it over its own, and the script
  then finds the file, which shows that mym placed the initrd and said where.

## Run

```sh
cmake --build --preset release
python3 tests/guest/linux/boot_test.py build/release/bin/mym /path/to/out
```

The test boots as `mym run fw_jump.elf --raw 0x80200000=Image` and as
`mym run --kernel Image`, each with `--initrd initrd.cpio` and a command line,
and each with `--harts 1` and with `--harts 4`. Each time it waits for the
shell prompt, runs a fixed list of commands and checks what each prints, then
powers the machine off and expects exit status 0. Among the commands are that
the kernel brought every hart up, and work for all of them at once. In the
kernel boot it also checks what the kernel found of mym's SBI, and reboots
through it once. Each boot takes a second or two. `--boot kernel` or
`--boot firmware` runs one way of booting, `--harts <n>` one number of harts,
and `--show-console` prints the guest's console.

To use the shell yourself:

```sh
build/release/bin/mym run --kernel /path/to/out/Image
```

It is run on a schedule rather than on every change (VER-CI-004), because of
the build it needs: `.github/workflows/scheduled.yml` builds the two files once
a week on Linux, or when started by hand, and boots them on every supported
host.
