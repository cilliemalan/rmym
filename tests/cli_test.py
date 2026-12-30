#!/usr/bin/env python3
"""Tests the mym command line against a real `mym` executable (INT-CLI-001,
INT-CLI-003, INT-CLI-004, INT-CLI-005, VER-UNIT-005; INT-GEN-002 in that the
executable under test uses only the shared library). Guest programs are
assembled here from instruction words, so no RISC-V toolchain is needed.

    cli_test.py <path to mym>
"""

import pathlib
import struct
import subprocess
import sys
import tempfile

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

        print(f"{check.failures} failures")
        return 1 if check.failures else 0


if __name__ == "__main__":
    sys.exit(main())
