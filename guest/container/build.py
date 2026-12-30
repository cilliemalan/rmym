#!/usr/bin/env python3
"""Builds what a container run needs beside the image (INT-CTR-006,
IMP-CTR-004): a kernel and an initramfs holding the init.

    build.py --work <scratch directory> --out <directory>

writes to --out:

    kernel      a stock Linux kernel, configured by linux.config here, with no
                source patches and no initramfs of its own
    initramfs   the init, init.c, and nothing else but the directory and the
                console device it starts with
    probe       the program the container test runs in its images,
                tests/guest/container/probe.c; no part of a container run
    volume.img  an empty ext4 file system of 4 MiB, for the container test to
                use as a volume; made with mke2fs, and left out without it

`mym run --container` looks for the first two in the directory MYM_SHARE
names, and then in share/mym beside the directory of the mym executable, so
--out <prefix>/share/mym installs them.

The kernel is the one the Linux boot test builds, pinned and built in the same
way by tests/guest/linux/build_linux.py, whose --work directory may be shared
with this one. The init and the probe are built with the same Clang, for
RISC-V, with no C library. Only the Python standard library is used.
"""

import argparse
import os
import pathlib
import shutil
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(ROOT / "tests" / "guest" / "linux"))

import build_linux as linux  # noqa: E402  (found by the path above)

PROBE = ROOT / "tests" / "guest" / "container" / "probe.c"

# A program for the guest with no C library: static, at fixed addresses, and
# with nothing the linker would want a runtime for.
CFLAGS = [
    "--target=riscv64-unknown-linux-gnu", "-march=rv64gc", "-mabi=lp64d", "-mno-relax",
    "-O2", "-static", "-nostdlib", "-ffreestanding", "-fno-stack-protector", "-fno-pic",
    "-fuse-ld=lld", "-Wl,--build-id=none", "-Wall", "-Wextra", "-Werror",
]


def compile_program(clang, source, out):
    """Compiles one C file into a static RISC-V executable."""
    out.parent.mkdir(parents=True, exist_ok=True)
    linux.run([clang, *CFLAGS, f"-I{HERE}", "-o", str(out), str(source)])
    linux.check_riscv_elf(out.name, out.read_bytes())
    return out.read_bytes()


def build_initramfs(init):
    """The initramfs: the init, and the console the kernel opens for it
    before it has mounted anything."""
    cpio = linux.Cpio()
    cpio.add("dev", 0o040755)
    cpio.add("dev/console", 0o020600, rdev=(5, 1))
    cpio.add("init", 0o100755, init)
    return cpio.finish()


def build_volume(work):
    """An empty ext4 file system for the container test's volume, with
    nothing left for the kernel to finish once it is mounted. None if the
    host has no mke2fs."""
    if shutil.which("mke2fs") is None:
        linux.log("no mke2fs: volume.img is not made, and the container test will pass "
                  "over its volumes")
        return None
    image = work / "build" / "container" / "volume.img"
    image.unlink(missing_ok=True)
    linux.run(["mke2fs", "-q", "-t", "ext4", "-L", "volume",
               "-U", "6d796d00-0000-4000-8000-000000000003",
               "-E", "root_owner=0:0,lazy_itable_init=0,lazy_journal_init=0,hash_seed="
                     "6d796d00-0000-4000-8000-000000000004",
               str(image), "4M"],
              env={**os.environ, "E2FSPROGS_FAKE_TIME": "1767225600"})
    return image.read_bytes()


def main():
    parser = argparse.ArgumentParser(
        description="Builds the kernel and the initramfs of a container run (INT-CTR-006).")
    parser.add_argument("--work", required=True, type=pathlib.Path,
                        help="scratch directory for downloads, sources and build trees; it "
                             "may be the one build_linux.py uses")
    parser.add_argument("--out", required=True, type=pathlib.Path,
                        help="directory to write kernel, initramfs and probe to")
    parser.add_argument("--clang", default="clang-22",
                        help="the Clang to cross-compile with (default %(default)s)")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1,
                        help="parallel make jobs (default %(default)s)")
    parser.add_argument("--no-kernel", action="store_true",
                        help="build the init and the probe only")
    arguments = parser.parse_args()

    work = arguments.work.resolve()
    if any(character in str(work) for character in " \t\"'$#\\:"):
        linux.fail(f"--work must be a path that make can take as it is, which {work} is not")
    start = time.monotonic()
    build = work / "build"
    outputs = {
        "initramfs": build_initramfs(
            compile_program(arguments.clang, HERE / "init.c", build / "container" / "init")),
        "probe": compile_program(arguments.clang, PROBE, build / "container" / "probe"),
    }
    if (volume := build_volume(work)) is not None:
        outputs["volume.img"] = volume
    if not arguments.no_kernel:
        for directory in (work / "downloads", work / "sources", build):
            directory.mkdir(parents=True, exist_ok=True)
        archive = linux.download(work / "downloads", linux.LINUX)
        source = linux.extract(archive, linux.LINUX, work / "sources")
        # The same build as the boot test's kernel, of another configuration
        # and in a tree of its own, with no initramfs inside it.
        linux.CONFIG_FRAGMENT = HERE / "linux.config"
        image = linux.build_linux(source, build / "linux-container", "",
                                  linux.llvm_variable(arguments.clang), arguments.jobs)
        outputs["kernel"] = image.read_bytes()

    arguments.out.mkdir(parents=True, exist_ok=True)
    for name, data in outputs.items():
        if linux.write_if_changed(arguments.out / name, data):
            linux.log(f"wrote {arguments.out / name}")
    linux.log(f"done in {time.monotonic() - start:.0f} s")


if __name__ == "__main__":
    main()
