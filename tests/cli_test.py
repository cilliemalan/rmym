#!/usr/bin/env python3
"""Tests the mym command line against a real `mym` executable (INT-CLI-001,
INT-CLI-003, INT-CLI-004, INT-CLI-005, INT-CLI-007, INT-CLI-009, VER-UNIT-005; INT-GEN-002 in that the
executable under test uses only the shared library). Guest programs are
assembled here from instruction words, so no RISC-V toolchain is needed.

    cli_test.py <path to mym>
"""

import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile

import oci_layout

RAM_BASE = 0x8000_0000
FAILURE = 125  # mym's own exit status for any failure of mym itself

# Registers.
ZERO, T0, T1, T2, A0 = 0, 5, 6, 7, 10


def i_type(imm, rs1, funct3, rd, opcode):
    return ((imm & 0xfff) << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | opcode


def s_type(imm, rs2, rs1, funct3, opcode):
    return (((imm >> 5) & 0x7f) << 25) | (rs2 << 20) | (rs1 << 15) | (funct3 << 12) | \
        ((imm & 0x1f) << 7) | opcode


def b_type(imm, rs2, rs1, funct3):
    return (((imm >> 12) & 1) << 31) | (((imm >> 5) & 0x3f) << 25) | (rs2 << 20) | (rs1 << 15) | \
        (funct3 << 12) | (((imm >> 1) & 0xf) << 8) | (((imm >> 11) & 1) << 7) | 0x63


def lui(rd, upper):
    return (upper << 12) | (rd << 7) | 0x37


def addi(rd, rs1, imm):
    return i_type(imm, rs1, 0, rd, 0x13)


def andi(rd, rs1, imm):
    return i_type(imm, rs1, 7, rd, 0x13)


def lbu(rd, rs1, imm):
    return i_type(imm, rs1, 4, rd, 0x03)


def sb(rs2, rs1, imm):
    return s_type(imm, rs2, rs1, 0, 0x23)


def sw(rs2, rs1, imm):
    return s_type(imm, rs2, rs1, 2, 0x23)


def beq(rs1, rs2, offset):
    return b_type(offset, rs2, rs1, 0)


def bne(rs1, rs2, offset):
    return b_type(offset, rs2, rs1, 1)


def jal(offset):
    return (((offset >> 20) & 1) << 31) | (((offset >> 1) & 0x3ff) << 21) | \
        (((offset >> 11) & 1) << 20) | (((offset >> 12) & 0xff) << 12) | 0x6f


WFI = 0x1050_0073

S0, S1 = 8, 9


def auipc(rd, upper):
    return (upper << 12) | (rd << 7) | 0x17


def add(rd, rs1, rs2):
    return (rs2 << 20) | (rs1 << 15) | (rd << 7) | 0x33


def bit_or(rd, rs1, rs2):
    return (rs2 << 20) | (rs1 << 15) | (6 << 12) | (rd << 7) | 0x33


def slli(rd, rs1, shift):
    return i_type(shift, rs1, 1, rd, 0x13)


# Where disk_guest keeps what it gives the disk, from the start of RAM.
DISK_GUEST_DATA = 0x2_0000


def disk_guest():
    """A guest that makes one request of the disk in the first virtio-mmio
    slot and powers off with the status the disk answered with as its exit
    code: 0 is success, 1 an I/O error. It brings the device up with a queue
    of eight at DISK_GUEST_DATA, where disk_guest_request has laid out the
    request, and notifies it. The same guest as tests/guest_code.hpp has."""
    return [
        auipc(S1, 0x20),             # the queue
        lui(S0, 0x10001),            # the slot
        addi(T0, ZERO, 1), sw(T0, S0, 0x70),    # status: acknowledged
        addi(T0, ZERO, 3), sw(T0, S0, 0x70),    # ... and a driver
        addi(T0, ZERO, 1), sw(T0, S0, 0x24),    # the upper half of the features
        sw(T0, S0, 0x20),                       # version 1, and nothing else
        addi(T0, ZERO, 11), sw(T0, S0, 0x70),   # features agreed
        sw(ZERO, S0, 0x30),                     # queue 0
        addi(T0, ZERO, 8), sw(T0, S0, 0x38),    # of eight
        lui(T2, 1),
        sw(S1, S0, 0x80),                       # the descriptors
        add(T1, S1, T2), sw(T1, S0, 0x90),      # what is available, a page on
        add(T1, T1, T2), sw(T1, S0, 0xa0),      # what is used, a page further
        addi(T0, ZERO, 1), sw(T0, S0, 0x44),    # ready
        addi(T0, ZERO, 15), sw(T0, S0, 0x70),   # the driver is ready
        sw(ZERO, S0, 0x50),                     # notify: the request is carried out
        lui(T2, 6), add(T1, S1, T2), lbu(A0, T1, 0),    # the status
        slli(A0, A0, 16), lui(T1, 3), addi(T1, T1, 0x333), bit_or(A0, A0, T1),
        lui(T0, 0x100), sw(A0, T0, 0),          # power off with that code
        jal(0),
    ]


def disk_guest_request(sector, data):
    """What disk_guest gives the disk, to be loaded at DISK_GUEST_DATA: a
    queue with one request available, a write of `data` at a sector."""
    base = RAM_BASE + DISK_GUEST_DATA
    blob = bytearray(0x6001)
    next_flag, write_flag = 1, 2
    struct.pack_into("<QIHH", blob, 0, base + 0x4000, 16, next_flag, 1)
    struct.pack_into("<QIHH", blob, 16, base + 0x5000, len(data), next_flag, 2)
    struct.pack_into("<QIHH", blob, 32, base + 0x6000, 1, write_flag, 0)
    struct.pack_into("<H", blob, 0x1002, 1)             # one chain is available: 0
    struct.pack_into("<IIQ", blob, 0x4000, 1, 0, sector)  # a write
    blob[0x5000:0x5000 + len(data)] = data
    blob[0x6000] = 0xee
    return bytes(blob)


def power_off(code):
    """Instructions that power the machine off with an exit code."""
    value = (code << 16) | 0x3333
    upper = (value + 0x800) >> 12
    return [lui(T0, 0x100), lui(T1, upper), addi(T1, T1, value & 0xfff), sw(T1, T0, 0)]


def print_text(text):
    """Instructions that write text to the UART."""
    words = [lui(T2, 0x10000)]
    for byte in text.encode():
        words += [addi(T1, ZERO, byte), sb(T1, T2, 0)]
    return words


def echo_until_q(code):
    """Echoes each byte received with 1 added, and powers off at 'q'."""
    return [
        lui(T2, 0x10000),
        lbu(T1, T2, 5),           # loop: line status
        andi(T1, T1, 1),
        beq(T1, ZERO, -8),        # nothing received yet
        lbu(A0, T2, 0),
        addi(T1, ZERO, ord("q")),
        beq(A0, T1, 16),          # to the power-off
        addi(A0, A0, 1),
        sb(A0, T2, 0),
        jal(-32),                 # back to loop
    ] + power_off(code)


def elf(words, address=RAM_BASE):
    """A minimal ELF64 RISC-V executable holding the given instruction words."""
    code = b"".join(struct.pack("<I", word) for word in words)
    header = struct.pack("<4sBBBB8xHHIQQQIHHHHHH", b"\x7fELF", 2, 1, 1, 0, 2, 243, 1, address,
                         64, 0, 0, 64, 56, 1, 0, 0, 0)
    segment = struct.pack("<IIQQQQQQ", 1, 7, 64 + 56, address, address, len(code), len(code),
                          0x1000)
    return header + segment + code


def kernel(code, load_offset=0x1000):
    """A kernel for a kernel boot: the RISC-V boot image header, which begins
    with a jump over itself, and then the given code."""
    jump_over = 0x0400006f  # jal x0, 64
    header = struct.pack("<IIQQQI4xQ8s4s4x", jump_over, 0, load_offset, 0, 0, 2, 0,
                         b"RISCV\0\0\0", b"RSC\x05")
    assert len(header) == 64
    return header + b"".join(struct.pack("<I", word) for word in code)


def greeting_kernel_words():
    """Writes 'K' to the SBI's debug console, then shuts down through the SBI."""
    A0, A1, A6, A7 = 10, 11, 16, 17
    ECALL = 0x00000073
    return [lui(A7, 0x44424), addi(A7, A7, 0x34e), addi(A6, 0, 2), addi(A0, 0, ord("K")), ECALL,
            lui(A7, 0x53525), addi(A7, A7, 0x354), addi(A6, 0, 0), addi(A0, 0, 0),
            addi(A1, 0, 0), ECALL, 0x0000006f]


class Checker:
    def __init__(self, mym, directory):
        self.mym = mym
        self.directory = pathlib.Path(directory)
        self.failures = 0

    def write(self, name, data):
        path = self.directory / name
        path.write_bytes(data)
        return str(path)

    def run(self, args, stdin=b""):
        return subprocess.run([self.mym, *args], input=stdin, capture_output=True, timeout=60)

    def expect(self, name, result, code, stdout=None, stderr_has=None):
        problems = []
        if result.returncode != code:
            problems.append(f"exit status {result.returncode}, expected {code}")
        if stdout is not None and result.stdout != stdout:
            problems.append(f"stdout {result.stdout!r}, expected {stdout!r}")
        if stderr_has is not None and stderr_has not in result.stderr:
            problems.append(f"stderr {result.stderr!r} lacks {stderr_has!r}")
        if problems:
            self.failures += 1
            print(f"FAIL {name}: " + "; ".join(problems))
        else:
            print(f"ok   {name}")

    def expect_equal(self, name, got, expected):
        if got != expected:
            self.failures += 1
            print(f"FAIL {name}")
        else:
            print(f"ok   {name}")


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with tempfile.TemporaryDirectory() as directory:
        check = Checker(sys.argv[1], directory)

        # INT-CLI-001.
        result = check.run(["--version"])
        check.expect("--version", result, 0)
        if not result.stdout.startswith(b"mym "):
            check.failures += 1
            print(f"FAIL --version output: {result.stdout!r}")

        # INT-CLI-003: UART output on stdout, exit with the guest's code.
        hello = check.write("hello.elf", elf(print_text("hello\n") + power_off(0)))
        check.expect("prints and exits 0", check.run(["run", hello]), 0, b"hello\n")
        seven = check.write("seven.elf", elf(print_text("x") + power_off(7)))
        check.expect("exits with the guest's code", check.run(["run", seven]), 7, b"x")
        large = check.write("large.elf", elf(power_off(0x1234)))
        check.expect("a large guest code becomes 124", check.run(["run", large]), 124)

        # INT-CLI-003, INT-CLI-005: UART input from stdin, repeatably.
        echo = check.write("echo.elf", elf(echo_until_q(3)))
        for attempt in range(3):
            check.expect(f"echoes piped input (run {attempt + 1})",
                         check.run(["run", "--stdin-first", echo], b"abc\x00\r\nq"), 3,
                         b"bcd\x01\x0e\x0b")
        check.expect("echoes input read while running", check.run(["run", echo], b"hiq"), 3, b"ij")

        # INT-CLI-004: end of input does not stop the machine...
        check.expect("runs on after end of input",
                     check.run(["run", check.write("late.elf", elf(
                         [addi(A0, ZERO, 1000), addi(A0, A0, -1), bne(A0, ZERO, -4)] +
                         print_text("done") + power_off(0)))]), 0, b"done")
        # ...but a guest that can never run again is a failure, not a hang.
        idle = check.write("idle.elf", elf(print_text("zz") + [WFI, jal(-4)]))
        check.expect("an idle guest with no input left fails", check.run(["run", idle]),
                     FAILURE, b"zz", b"idle")

        # Options: a raw image with an entry point, and a different RAM size.
        raw = check.write("raw.bin", b"".join(
            struct.pack("<I", word) for word in print_text("raw") + power_off(2)))
        check.expect("raw image and entry point",
                     check.run(["run", "--ram", "2", "--raw", f"{RAM_BASE + 0x100000:#x}={raw}",
                                "--entry", f"{RAM_BASE + 0x100000:#x}"]), 2, b"raw")
        check.expect("raw image outside RAM",
                     check.run(["run", "--ram", "1", "--raw", f"{RAM_BASE + 0x100000:#x}={raw}"]),
                     FAILURE, b"", b"invalid image")

        # INT-CLI-003, BEH-BOOT-006: the initrd is in the page below the device
        # tree, whose address is in a1. This guest prints its first byte.
        A1 = 11
        shows_initrd = check.write("initrd.elf", elf(
            [addi(T0, A1, -2048), addi(T0, T0, -2048), lbu(T1, T0, 0), lui(T2, 0x10000),
             sb(T1, T2, 0)] + power_off(0)))
        initrd = check.write("initrd.bin", b"R" + b"\x00" * 99)
        check.expect("initrd and command line",
                     check.run(["run", "--initrd", initrd, "--append", "console=ttyS0 quiet",
                                shows_initrd]), 0, b"R")
        check.expect("missing initrd",
                     check.run(["run", "--initrd", str(check.directory / "none.bin"), hello]),
                     FAILURE, b"", b"cannot read")
        check.expect("initrd larger than RAM",
                     check.run(["run", "--ram", "1", "--initrd", check.write(
                         "big.bin", b"\x00" * (2 << 20)), hello]), FAILURE, b"", b"invalid image")
        check.expect("command line without a value", check.run(["run", hello, "--append"]),
                     FAILURE, b"", b"needs a value")

        # INT-CLI-003, INT-CLI-006: a kernel boot. No ELF and no firmware:
        # mym is the kernel's SBI.
        greeting = check.write("kernel.img", kernel(greeting_kernel_words()))
        check.expect("kernel boot", check.run(["run", "--ram", "1", "--kernel", greeting]), 0,
                     b"K")
        # INT-CLI-003: --harts sets the hart count. In a kernel boot only
        # hart 0 enters the kernel (BEH-BOOT-008), so it greets once.
        check.expect("kernel boot on several harts",
                     check.run(["run", "--ram", "1", "--harts", "4", "--kernel", greeting]), 0,
                     b"K")
        check.expect("no harts", check.run(["run", "--harts", "0", hello]), FAILURE, b"",
                     b"invalid argument")
        check.expect("kernel boot with an initrd and a command line",
                     check.run(["run", "--kernel", greeting, "--initrd", initrd, "--append",
                                "quiet"]), 0, b"K")
        check.expect("kernel that is not one", check.run(["run", "--kernel", raw]), FAILURE, b"",
                     b"invalid image")
        check.expect("kernel with an ELF", check.run(["run", "--kernel", greeting, hello]),
                     FAILURE, b"", b"invalid state")
        check.expect("kernel with an entry point",
                     check.run(["run", "--kernel", greeting, "--entry", f"{RAM_BASE:#x}"]),
                     FAILURE, b"", b"invalid state")
        check.expect("missing kernel",
                     check.run(["run", "--kernel", str(check.directory / "none.img")]), FAILURE,
                     b"", b"cannot read")

        # Failures of mym itself exit with 125 and say why on stderr.
        check.expect("no arguments", check.run([]), FAILURE, b"", b"Usage")
        check.expect("no image", check.run(["run"]), FAILURE, b"", b"image")
        check.expect("unknown option", check.run(["run", "--bogus", "1", hello]), FAILURE, b"",
                     b"unknown option")
        check.expect("missing file", check.run(["run", str(check.directory / "none.elf")]),
                     FAILURE, b"", b"cannot read")
        check.expect("not an ELF", check.run(["run", raw]), FAILURE, b"", b"invalid image")
        check.expect("bad RAM size", check.run(["run", "--ram", "0", hello]), FAILURE, b"",
                     b"invalid argument")
        # INT-CFG-003: forcing the JIT works where the build has one for the
        # host, and is refused where it has none.
        forced = check.run(["run", "--tier", "jit", hello])
        if forced.returncode == 0:
            check.expect("JIT forced", forced, 0, b"hello\n")
        else:
            check.expect("JIT forced without a JIT", forced, FAILURE, b"", b"unsupported")
        check.expect("interpreter tier", check.run(["run", "--tier", "interpreter", hello]), 0,
                     b"hello\n")

        # INT-CLI-007: a disk. What the guest writes is kept only if the
        # disk is given with ,commit, and then when the guest powers off.
        writer = check.write("writer.elf", elf(disk_guest()))
        content = bytes(range(256)) * 32                      # sixteen sectors
        written = b"\x5a" * 512
        after = content[:5 * 512] + written + content[6 * 512:]
        request = f"{RAM_BASE + DISK_GUEST_DATA:#x}=" + check.write(
            "request.bin", disk_guest_request(5, written))
        disk = pathlib.Path(check.write("disk.img", content))

        def with_disk(*arguments):
            return check.run(["run", "--ram", "1", writer, "--raw", request, *arguments])

        check.expect("a guest writes to its disk", with_disk("--disk", str(disk)), 0)
        check.expect_equal("and the file is as it was", disk.read_bytes(), content)
        check.expect("a read-only disk refuses the write", with_disk("--disk", f"{disk},ro"), 1)
        check.expect_equal("and the file is as it was", disk.read_bytes(), content)
        check.expect("a committed disk takes it", with_disk("--disk", f"{disk},commit"), 0)
        check.expect_equal("and the file has what was written", disk.read_bytes(), after)

        # A file's name may have a comma of its own, and the disks are the
        # machine's in the order given: the guest writes to the first.
        comma = pathlib.Path(check.write("a,b.img", content))
        other = pathlib.Path(check.write("other.img", content))
        check.expect("the first disk is the first given",
                     with_disk("--disk", f"{comma},commit", "--disk", f"{other},commit"), 0)
        check.expect_equal("it was written", comma.read_bytes(), after)
        check.expect_equal("and the second was not", other.read_bytes(), content)

        # --disk-capacity: one block is not room for a write that crosses
        # from one block into the next.
        crossing = f"{RAM_BASE + DISK_GUEST_DATA:#x}=" + check.write(
            "crossing.bin", disk_guest_request(7, b"\x33" * 1024))
        fresh = pathlib.Path(check.write("fresh.img", content))
        check.expect("a write past the capacity fails in the guest",
                     check.run(["run", "--ram", "1", writer, "--raw", crossing,
                                "--disk-capacity", "4K", "--disk", f"{fresh},commit"]), 1)
        check.expect("and succeeds within it",
                     check.run(["run", "--ram", "1", writer, "--raw", crossing,
                                "--disk-capacity", "8192", "--disk", f"{fresh},commit"]), 0)
        check.expect_equal("and is kept", fresh.read_bytes(),
                           content[:7 * 512] + b"\x33" * 1024 + content[9 * 512:])

        check.expect("a disk file that is not there",
                     with_disk("--disk", str(check.directory / "none.img")), FAILURE, b"",
                     b"host failure")
        check.expect("a disk file that is not whole sectors",
                     with_disk("--disk", check.write("ragged.img", b"x" * 700)), FAILURE, b"",
                     b"invalid image")
        check.expect("five disks", with_disk(*["--disk", str(disk)] * 5), FAILURE, b"",
                     b"at most four")
        check.expect("a capacity that is not whole blocks",
                     with_disk("--disk-capacity", "1000", "--disk", str(disk)), FAILURE, b"",
                     b"invalid argument")
        check.expect("a capacity that is no size",
                     with_disk("--disk-capacity", "lots", "--disk", str(disk)), FAILURE, b"",
                     b"--disk-capacity")

        # INT-CLI-009, INT-CTR-002, INT-CTR-003: the root disk of a container
        # image, from a layout that is a directory or a tar archive of one.
        layers = [
            [("dir", "bin"), ("file", "bin/tool", b"\x7fELF" + bytes(5000), 0o755),
             ("hardlink", "bin/also", "bin/tool"), ("symlink", "lib", "usr/lib"),
             ("file", "etc/passwd", b"root:x:0:0:root:/root:/bin/sh\n"),
             ("file", "gone", b"gone"), ("dir", "emptied"), ("file", "emptied/old", b"old"),
             ("char", "dev/null"),
             ("file", "noted", b"", {"uid": 1000, "gid": 1000, "xattrs": {"user.note": "n"}})],
            [("whiteout", "gone"), ("opaque", "emptied"), ("file", "emptied/new", b"new")] +
            [("file", f"many/{index:04d}-{'n' * 50}", str(index).encode())
             for index in range(200)],
        ]
        layout = check.directory / "layout"
        oci_layout.make_layout(layout, layers)
        archive = check.directory / "layout.tar"
        oci_layout.make_layout(archive, layers, archive=True)
        root = check.directory / "root.img"
        check.expect("flattens a container image",
                     check.run(["image", "flatten", str(layout), "-o", str(root)]), 0, b"")
        disk = root.read_bytes() if root.exists() else b""
        check.expect_equal("to an EROFS file system of whole blocks",
                           (disk[1024:1028], len(disk) % 4096), (b"\xe2\xe1\xf5\xe0", 0))
        again = check.directory / "again.img"
        check.expect("and from an archive of the layout",
                     check.run(["image", "flatten", "-o", str(again), str(archive)]), 0, b"")
        check.expect_equal("to the same bytes", again.read_bytes(), disk)
        # The file system's own tools, where there are any, say what they
        # make of it.
        fsck = shutil.which("fsck.erofs")
        if fsck:
            out = check.directory / "extracted"
            result = subprocess.run([fsck, f"--extract={out}", str(root)], capture_output=True)
            check.expect_equal("fsck.erofs accepts it", result.returncode, 0)
            names = sorted(str(path.relative_to(out)) for path in out.rglob("*"))
            check.expect_equal("and finds the files of the image in it",
                               ([name for name in names if not name.startswith("many/")],
                                len(names),
                                (out / "bin/tool").read_bytes() if (out / "bin/tool").exists() else b"",
                                (out / "many" / f"0199-{'n' * 50}").read_bytes()
                                if (out / "many").exists() else b""),
                               (["bin", "bin/also", "bin/tool", "dev", "emptied", "emptied/new",
                                 "etc", "etc/passwd", "lib", "many", "noted"], 211,
                                b"\x7fELF" + bytes(5000), b"199"))
        else:
            print("skip fsck.erofs is not installed")

        other = check.directory / "amd64"
        oci_layout.make_layout(other, layers, oci_layout.image_config(architecture="amd64"))
        missing = check.directory / "none.img"
        check.expect("an image for another machine",
                     check.run(["image", "flatten", str(other), "-o", str(missing)]), FAILURE,
                     b"", b"linux/riscv64")
        check.expect("a layout that is not there",
                     check.run(["image", "flatten", str(check.directory / "nowhere"), "-o",
                                str(missing)]), FAILURE, b"", b"mym:")
        blob = next(path for path in sorted((layout / "blobs/sha256").iterdir())
                    if path.read_bytes()[:2] == b"\x1f\x8b")
        blob.write_bytes(blob.read_bytes() + b"\x00")  # still gzip, and no longer the blob
        check.expect("a layer that is not what its digest says",
                     check.run(["image", "flatten", str(layout), "-o", str(missing)]), FAILURE,
                     b"", b"mym:")
        check.expect_equal("and nothing is written for any of them",
                           [path.name for path in check.directory.glob("none.img*")], [])
        check.expect("image with nothing to do", check.run(["image"]), FAILURE, b"", b"Usage")
        check.expect("flatten with no output", check.run(["image", "flatten", str(layout)]),
                     FAILURE, b"", b"Usage")

        print(f"{check.failures} failures")
        return 1 if check.failures else 0


if __name__ == "__main__":
    sys.exit(main())
