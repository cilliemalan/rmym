# The guest side of a container run

`mym run --container` runs a container image in a machine of its own
([ADR-0012](../../docs/adr/0012-a-container-image-is-flattened-into-a-disk.md)).
The image supplies the files and says what to run. Everything else that runs
in the machine is here:

- `init.c`: the init, the guest's first process (INT-CTR-009, INT-CTR-010).
  It is in an initramfs, never in the image. It mounts the image's root disk
  read-only with a tmpfs over it, mounts `/proc`, `/sys`, `/dev`, `/tmp`,
  `/run` and the volumes, runs the command as the user it was told, reaps
  what is orphaned, and powers the machine off with the command's exit code.
- `nolibc.h`: what the init needs of a C library, which is all the C library
  it has.
- `linux.config`: the configuration of the kernel, a stock Linux with no
  source patches. It is the boot test's kernel with EROFS, overlayfs, ext4,
  `/dev/mem`, and the sockets and terminals ordinary programs expect.
- `build.py`: builds the kernel and the initramfs.

mym ships neither a kernel nor the init as binaries. Build them once:

```sh
python3 guest/container/build.py --work /path/to/scratch --out /path/to/share
```

This needs Clang and LLD 22, `make`, `flex`, `bison`, `bc` and `curl`, as the
[Linux boot test](../../tests/guest/linux/README.md) does, and may share its
`--work` directory. It writes `kernel` and `initramfs`, and, for the
container test, `probe` and `volume.img` (the last needs `mke2fs`).

A container run finds the two files in the directory `MYM_SHARE` names, or in
`share/mym` beside the directory of the `mym` executable, or is told where
they are:

```sh
MYM_SHARE=/path/to/share mym run --container image.tar
mym run --container image.tar --kernel /path/to/share/kernel --initrd /path/to/share/initramfs
```

## What the init is told

`mym` settles what is to run, from the image's configuration and its own
command line (INT-CTR-007), and appends it to the initramfs as a second cpio
archive of one file, `/mym-run` (INT-CTR-008): records of a name and a value,
each ended by a NUL. `init.c` lists them.

## The console

The machine has one UART, and it is the command's standard input, output and
error (INT-CTR-011). The init sets it to pass every byte as it is, so that
what the command writes is what `mym` prints: there is no terminal, with its
echo and its line editing, between them. It then writes a short word that
`mym` waits for before it sends any input, and does not print: input that
arrived sooner would have been through the terminal's habits.

## The exit code

Linux's own power-off says nothing of why. The init maps the machine's power
device through `/dev/mem` and writes the command's exit code to it
(BEH-DEV-001), or 128 plus the number of the signal that killed the command;
127 or 126 if the command was not found or could not be executed; and 125 if
the init itself could not do its work, with a line on the console that says
what. `mym run` reports any code above 124 as 124 (INT-CLI-004).

## The test

[`tests/guest/container`](../../tests/guest/container) runs images made by
the test itself around one program, `probe.c`:

```sh
python3 tests/guest/container/container_test.py build/release/bin/mym /path/to/share
```
