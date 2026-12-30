#!/usr/bin/env python3
"""Builds the guest for mym's Linux boot test (VER-SYS-002, BEH-BOOT-005,
BEH-BOOT-010): stock OpenSBI and a stock Linux kernel, pinned to release tags
and built with no source patches, and an initramfs with a stock busybox shell,
embedded in the kernel.

    build_linux.py --work <scratch directory> --out <directory>

writes exactly four files to --out:

    Image         the kernel with its initramfs. `mym run --kernel Image` boots
                  it with no firmware; under OpenSBI it is loaded at
                  0x8020_0000
    fw_jump.elf   OpenSBI, linked to run from 0x8000_0000, for the boot with
                  firmware
    initrd.cpio   a second, tiny initramfs holding one file, for the boot test
                  to hand over with --initrd: the kernel unpacks it over the
                  one it carries
    disk.img      a disk file of 8 MiB with an ext4 file system holding one
                  file, for the boot test to give the machine with --disk

Everything is downloaded as a release archive whose SHA-256 is fixed below,
and built with Clang and LLD as the cross toolchain, so no RISC-V GCC is
needed. A second run repeats only the steps whose inputs changed. Only the
Python standard library is used, and `mke2fs` for the disk.
"""

import argparse
import hashlib
import io
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import time

HERE = pathlib.Path(__file__).resolve().parent
CONFIG_FRAGMENT = HERE / "linux.config"

USER_AGENT = "curl"  # Generic: a download says nothing about who is asking.

# --- Pins --------------------------------------------------------------------

OPENSBI_VERSION = "1.9"
OPENSBI = (
    f"opensbi-{OPENSBI_VERSION}.tar.gz",
    f"https://github.com/riscv-software-src/opensbi/archive/refs/tags/v{OPENSBI_VERSION}.tar.gz",
    "f6c4985843d6d878b5b511d7d7a930b6b541d3d9305371f2d9780765428f66f4",
)

LINUX_VERSION = "6.18.71"  # Longterm.
LINUX = (
    f"linux-{LINUX_VERSION}.tar.xz",
    f"https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-{LINUX_VERSION}.tar.xz",
    "d11c81147c62c5e79497a5b21c53e157cc76ffca768b677f52d8433664896536",
)

ALPINE_VERSION = "3.25.1"
ALPINE = (
    f"alpine-minirootfs-{ALPINE_VERSION}-riscv64.tar.gz",
    "https://dl-cdn.alpinelinux.org/alpine/v3.25/releases/riscv64/"
    f"alpine-minirootfs-{ALPINE_VERSION}-riscv64.tar.gz",
    "a063c755016f21902d3fee36674737e9dffd2008b610eeefe59221512c93cd72",
)

# --- Where things go in guest memory -------------------------------------------
#
# mym has no firmware of its own. It loads OpenSBI at the start of RAM, the
# kernel 2 MiB above it (the alignment a 64-bit RISC-V kernel needs), and
# starts OpenSBI with its generated device tree in the last pages of RAM.
#
# OpenSBI edits the device tree it hands on, and grows it while doing so, so it
# must first move it away from the end of RAM, where there is no room to grow.
# These are OpenSBI build options, not patches. The tree goes 32 MiB above the
# kernel: far enough that the kernel and its BSS cannot reach it (the build
# fails if they come within FDT_GAP of it), near enough that it is inside RAM
# on a machine with 64 MiB. Linux reserves the tree wherever it finds it.
RAM_BASE = 0x8000_0000
FW_TEXT_START = RAM_BASE
KERNEL_ADDR = RAM_BASE + 0x20_0000
FDT_ADDR = RAM_BASE + 0x220_0000
FDT_GAP = 0x40_0000  # Kept free between the end of the kernel and the tree.

# --- The initramfs -------------------------------------------------------------

# What is kept of the Alpine root file system: busybox and the C library it is
# linked against. Every symbolic link that leads to one of these is kept too,
# which is how the applets (sh, mount, awk, ...) get their names.
KEEP_FILES = {
    "bin/busybox",
    "lib/ld-musl-riscv64.so.1",
    "etc/passwd",
    "etc/group",
    "etc/alpine-release",
}
ELF_FILES = ("bin/busybox", "lib/ld-musl-riscv64.so.1")
DIRECTORIES = {
    "bin": 0o755, "sbin": 0o755, "usr": 0o755, "usr/bin": 0o755, "usr/sbin": 0o755,
    "lib": 0o755, "etc": 0o755, "dev": 0o755, "proc": 0o755, "sys": 0o755,
    "tmp": 0o1777, "root": 0o700, "run": 0o755,
}

# The one file of the initrd the boot test hands over, and what it says. The
# kernel unpacks an initrd it is given over the initramfs it carries, so the
# file is there only if mym placed the initrd and told the kernel where.
INITRD_FILE = "etc/mym-initrd"
INITRD_TEXT = "handed over by mym\n"

# The disk file the boot test gives the machine: its size, and the one file
# of its file system and what that says.
DISK_SIZE_MIB = 8
DISK_FILE = "on-the-disk"
DISK_TEXT = "read from a disk\n"

# The line /init prints when user space is up, and the shell's prompt. The boot
# test waits for both.
INIT_MARKER = "mym-linux: init"
PROMPT = "mym# "

# PID 1. The interactive shell is its child, so that the shell ending (end of
# input, `exit`) powers the machine off instead of panicking the kernel. `+m`:
# /dev/console cannot be a controlling terminal, so there is no job control to
# offer. Nothing here sleeps: guest time is expensive on an interpreter.
INIT = f"""#!/bin/sh
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t tmpfs tmpfs /tmp
mount -t tmpfs tmpfs /run
# Keep kernel messages out of the shell's output; panics still show.
dmesg -n 1
echo "{INIT_MARKER}: $(uname -sr) on $(uname -m), starting a shell"
export HOME=/root PS1='{PROMPT}'
cd /root
/bin/sh +m
echo "{INIT_MARKER}: the shell exited with $?, powering off"
poweroff -f
"""


def log(message):
    print(f"build_linux: {message}", flush=True)


def fail(message):
    sys.exit(f"build_linux: {message}")


def run(command, **kwargs):
    result = subprocess.run(command, **kwargs)
    if result.returncode != 0:
        fail(f"command failed with status {result.returncode}: {' '.join(map(str, command))}")


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as file:
        while block := file.read(1 << 20):
            digest.update(block)
    return digest.hexdigest()


def write_if_changed(path, data):
    """Leaves an unchanged file alone, so that make does not rebuild from it."""
    if path.exists() and path.read_bytes() == data:
        return False
    path.write_bytes(data)
    return True


def download(downloads, pin):
    """Returns the path of a pinned archive, fetching it if it is not there.
    The hash is checked on every run, not only after a download."""
    name, url, expected = pin
    path = downloads / name
    if not path.exists():
        log(f"downloading {url}")
        partial = path.with_name(name + ".part")
        run(["curl", "--fail", "--silent", "--show-error", "--location", "--proto", "=https",
             "--user-agent", USER_AGENT, "--output", str(partial), url])
        partial.rename(path)
    actual = sha256(path)
    if actual != expected:
        fail(f"{path} has SHA-256 {actual}, expected {expected}; delete it to download again")
    return path


def extract(archive, pin, sources):
    """Unpacks an archive into a directory of its own and returns the one
    directory it holds. The archive is data until it is built: the `data` filter
    refuses members that would land outside the directory or carry devices."""
    directory = sources / pin[0].split(".tar")[0]
    stamp = directory.with_name(directory.name + ".extracted")
    if not (stamp.exists() and stamp.read_text() == pin[2]):
        log(f"extracting {archive.name}")
        if directory.exists():
            shutil.rmtree(directory)
        directory.mkdir(parents=True)
        with tarfile.open(archive) as tar:
            tar.extractall(directory, filter="data")
        stamp.write_text(pin[2])
    (top,) = directory.iterdir()
    return top


class Cpio:
    """Writes an initramfs in the `newc` cpio format the kernel unpacks. Every
    entry belongs to root and has time zero, so the same inputs give the same
    bytes, and no root privilege is needed to make device nodes."""

    def __init__(self):
        self.out = io.BytesIO()
        self.inode = 0

    def add(self, name, mode, data=b"", rdev=(0, 0)):
        self.inode += 1
        encoded = name.encode() + b"\0"
        fields = (self.inode, mode, 0, 0, 2 if mode & 0o170000 == 0o040000 else 1, 0, len(data),
                  0, 0, rdev[0], rdev[1], len(encoded), 0)
        self.out.write(b"070701" + b"".join(b"%08X" % field for field in fields))
        self.out.write(encoded)
        self.pad()
        self.out.write(data)
        self.pad()

    def pad(self):
        self.out.write(b"\0" * (-self.out.tell() % 4))

    def finish(self):
        self.add("TRAILER!!!", 0)
        self.out.write(b"\0" * (-self.out.tell() % 512))
        return self.out.getvalue()


def resolve(link, target):
    """Where a symbolic link at `link` leads, as a path relative to the root."""
    parts = [] if target.startswith("/") else link.split("/")[:-1]
    for part in target.split("/"):
        if part == "..":
            if parts:
                parts.pop()
        elif part not in ("", "."):
            parts.append(part)
    return "/".join(parts)


def check_riscv_elf(name, data):
    # ELF64, little-endian, e_machine 243 (RISC-V).
    if data[:6] != b"\x7fELF\x02\x01" or struct.unpack_from("<H", data, 18)[0] != 243:
        fail(f"{name} in the Alpine root file system is not a 64-bit RISC-V ELF file")


def build_initramfs(alpine, path):
    """Makes the initramfs from the Alpine archive without unpacking it to
    disk: busybox, musl, the applet links, /init and /dev/console."""
    S_IFDIR, S_IFREG, S_IFLNK, S_IFCHR = 0o040000, 0o100000, 0o120000, 0o020000
    entries = {name: (S_IFDIR | mode, b"", (0, 0)) for name, mode in DIRECTORIES.items()}
    with tarfile.open(alpine) as tar:
        members = [(member.name.removeprefix("./"), member) for member in tar]
        for name, member in members:
            if member.isreg() and name in KEEP_FILES:
                entries[name] = (S_IFREG | (member.mode & 0o7777), tar.extractfile(member).read(),
                                 (0, 0))
        for name, member in members:
            if member.issym() and resolve(name, member.linkname) in KEEP_FILES and \
                    name.rpartition("/")[0] in DIRECTORIES:
                entries[name] = (S_IFLNK | 0o777, member.linkname.encode(), (0, 0))
    missing = KEEP_FILES - entries.keys()
    if missing:
        fail(f"the Alpine root file system has no {', '.join(sorted(missing))}")
    for name in ELF_FILES:
        check_riscv_elf(name, entries[name][1])
    if "bin/sh" not in entries:
        fail("the Alpine root file system has no /bin/sh")
    # The kernel opens /dev/console for init before init can mount devtmpfs.
    entries["dev/console"] = (S_IFCHR | 0o600, b"", (5, 1))
    entries["init"] = (S_IFREG | 0o755, INIT.encode(), (0, 0))

    cpio = Cpio()
    for name in sorted(entries):  # A directory sorts before what is in it.
        mode, data, rdev = entries[name]
        cpio.add(name, mode, data, rdev)
    data = cpio.finish()
    if write_if_changed(path, data):
        log(f"wrote {path.name}: {len(entries)} entries, {len(data)} bytes")


def build_initrd():
    """The initrd for --initrd: one file, in a directory the kernel's own
    initramfs has already made."""
    cpio = Cpio()
    cpio.add(INITRD_FILE, 0o100644, INITRD_TEXT.encode())
    return cpio.finish()


def build_disk(work):
    """The disk file: an ext4 file system made by mke2fs from a directory,
    with nothing left for the kernel to finish in the background once it is
    mounted, which would be writes the test did not ask for."""
    if shutil.which("mke2fs") is None:
        fail("mke2fs (e2fsprogs) is needed to make the disk file")
    root = work / "build" / "disk-root"
    shutil.rmtree(root, ignore_errors=True)
    root.mkdir(parents=True)
    (root / DISK_FILE).write_text(DISK_TEXT)
    image = work / "build" / "disk.img"
    image.unlink(missing_ok=True)
    run(["mke2fs", "-q", "-t", "ext4", "-L", "mym", "-d", str(root),
         "-U", "6d796d00-0000-4000-8000-000000000001",
         "-E", "root_owner=0:0,lazy_itable_init=0,lazy_journal_init=0,hash_seed="
               "6d796d00-0000-4000-8000-000000000002",
         str(image), f"{DISK_SIZE_MIB}M"],
        env={**os.environ, "E2FSPROGS_FAKE_TIME": "1767225600"})
    return image.read_bytes()


def llvm_variable(clang):
    """The LLVM= value both OpenSBI's and the kernel's makefiles take, from the
    name of the Clang to use: `clang-22` gives `-22`, `/dir/clang` gives `/dir/`
    and plain `clang` gives `1`. The other tools are found the same way."""
    directory, _, name = clang.rpartition("/")
    match = re.fullmatch(r"clang(-[0-9.]+)?", name)
    if not match or (directory and match[1]):
        fail(f"--clang must be clang, clang-<version> or <directory>/clang, not {clang}")
    if directory:
        return directory + "/"
    return match[1] or "1"


def build_opensbi(source, build, llvm, jobs):
    log(f"building OpenSBI {OPENSBI_VERSION}")
    run(["make", "-C", str(source), f"O={build}", f"-j{jobs}",
         "PLATFORM=generic", f"LLVM={llvm}",
         f"FW_TEXT_START={FW_TEXT_START:#x}",
         f"FW_JUMP_ADDR={KERNEL_ADDR:#x}",
         f"FW_JUMP_FDT_ADDR={FDT_ADDR:#x}",
         "FW_JUMP=y", "FW_DYNAMIC=n", "FW_PAYLOAD=n",
         "BUILD_INFO=n"], stdout=subprocess.DEVNULL)
    elf = build / "platform" / "generic" / "firmware" / "fw_jump.elf"
    header = elf.read_bytes()[:64]
    machine, entry = struct.unpack_from("<H", header, 18)[0], struct.unpack_from("<Q", header, 24)[0]
    if header[:6] != b"\x7fELF\x02\x01" or machine != 243 or entry != FW_TEXT_START:
        fail(f"{elf} is not a 64-bit RISC-V ELF file entered at {FW_TEXT_START:#x}")
    return elf


def fragment_lines(text):
    """The requirements a configuration fragment makes: (symbol, value), where
    the value is None for `# CONFIG_X is not set`."""
    for line in text.splitlines():
        if match := re.fullmatch(r"(CONFIG_\w+)=(.*)", line):
            yield match[1], match[2]
        elif match := re.fullmatch(r"# (CONFIG_\w+) is not set", line):
            yield match[1], None
        elif line and not line.startswith("#"):
            fail(f"{CONFIG_FRAGMENT.name}: cannot read the line: {line}")


def check_config(fragment, config):
    """Fails unless the final .config honours every line of the fragment.
    allnoconfig drops, without a word, an option whose dependencies are unmet."""
    final = dict(re.findall(r"^(CONFIG_\w+)=(.*)$", config, re.MULTILINE))
    wrong = []
    for symbol, value in fragment_lines(fragment):
        if final.get(symbol) != value:
            wanted = f"{symbol}={value}" if value is not None else f"{symbol} not set"
            got = f"{symbol}={final[symbol]}" if symbol in final else "not set"
            wrong.append(f"  wanted {wanted}, got {got}")
    if wrong:
        fail("the kernel configuration did not take:\n" + "\n".join(wrong))


def build_linux(source, build, initramfs, llvm, jobs):
    # A fixed identity and date: the kernel's banner would otherwise carry the
    # builder's user name, host name and the time of the build.
    environment = dict(os.environ, KBUILD_BUILD_TIMESTAMP="Thu Jan  1 00:00:00 UTC 1970",
                       KBUILD_BUILD_USER="mym", KBUILD_BUILD_HOST="mym",
                       KBUILD_BUILD_VERSION="1")
    make = ["make", "-C", str(source), f"O={build}", f"-j{jobs}", "ARCH=riscv", f"LLVM={llvm}"]

    fragment = CONFIG_FRAGMENT.read_text() + f'CONFIG_INITRAMFS_SOURCE="{initramfs}"\n'
    build.mkdir(parents=True, exist_ok=True)
    applied = build / "mym.fragment"
    config = build / ".config"
    if not (config.exists() and applied.exists() and applied.read_text() == fragment):
        log("configuring Linux")
        pending = build / "mym.fragment.pending"
        pending.write_text(fragment)
        run(make + [f"KCONFIG_ALLCONFIG={pending}", "allnoconfig"],
            env=environment, stdout=subprocess.DEVNULL)
        check_config(fragment, config.read_text())
        pending.rename(applied)
    check_config(fragment, config.read_text())

    log(f"building Linux {LINUX_VERSION}")
    run(make + ["Image"], env=environment, stdout=subprocess.DEVNULL)
    image = build / "arch" / "riscv" / "boot" / "Image"
    check_image(image)
    return image


def check_image(image):
    """Checks the RISC-V boot image header, and that the kernel, with the BSS
    that follows the file in memory, stays clear of the device tree."""
    header = image.read_bytes()[:64]
    text_offset, image_size = struct.unpack_from("<QQ", header, 8)
    if header[48:56] != b"RISCV\0\0\0" or header[56:60] != b"RSC\x05":
        fail(f"{image} has no RISC-V boot image header")
    if RAM_BASE + text_offset != KERNEL_ADDR:
        fail(f"the kernel wants to be {text_offset:#x} above the start of RAM, "
             f"not at {KERNEL_ADDR:#x}")
    end = KERNEL_ADDR + image_size
    if end + FDT_GAP > FDT_ADDR:
        fail(f"the kernel ends at {end:#x}, too close to the device tree at {FDT_ADDR:#x}")
    log(f"Image: {image.stat().st_size} bytes in the file, {image_size} in memory, "
        f"ends at {end:#x}; the device tree goes at {FDT_ADDR:#x}")


def main():
    parser = argparse.ArgumentParser(
        description="Builds OpenSBI and a Linux kernel with a busybox initramfs for mym's "
                    "Linux boot test (VER-SYS-002).")
    parser.add_argument("--work", required=True, type=pathlib.Path,
                        help="scratch directory for downloads, sources and build trees; "
                             "keep it to make the next build quick")
    parser.add_argument("--out", required=True, type=pathlib.Path,
                        help="directory to write fw_jump.elf, Image, initrd.cpio and "
                             "disk.img to")
    parser.add_argument("--clang", default="clang-22",
                        help="the Clang to cross-compile with: clang, clang-<version> or "
                             "<directory>/clang; ld.lld and the llvm- tools are taken from "
                             "beside it, with the same suffix (default %(default)s)")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1,
                        help="parallel make jobs (default %(default)s)")
    arguments = parser.parse_args()

    work = arguments.work.resolve()
    if any(character in str(work) for character in " \t\"'$#\\:"):
        fail(f"--work must be a path that make can take as it is, which {work} is not")
    llvm = llvm_variable(arguments.clang)
    start = time.monotonic()

    downloads = work / "downloads"
    sources = work / "sources"
    for directory in (downloads, sources, work / "build"):
        directory.mkdir(parents=True, exist_ok=True)

    archives = {pin: download(downloads, pin) for pin in (OPENSBI, LINUX, ALPINE)}
    opensbi_source = extract(archives[OPENSBI], OPENSBI, sources)
    linux_source = extract(archives[LINUX], LINUX, sources)

    initramfs = work / "build" / "initramfs.cpio"
    build_initramfs(archives[ALPINE], initramfs)
    firmware = build_opensbi(opensbi_source, work / "build" / "opensbi", llvm, arguments.jobs)
    image = build_linux(linux_source, work / "build" / "linux", initramfs, llvm, arguments.jobs)

    arguments.out.mkdir(parents=True, exist_ok=True)
    outputs = (("fw_jump.elf", firmware.read_bytes()), ("Image", image.read_bytes()),
               ("initrd.cpio", build_initrd()), ("disk.img", build_disk(work)))
    for name, data in outputs:
        if write_if_changed(arguments.out / name, data):
            log(f"wrote {arguments.out / name}")
    log(f"done in {time.monotonic() - start:.0f} s")


if __name__ == "__main__":
    main()
