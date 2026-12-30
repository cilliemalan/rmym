#!/usr/bin/env python3
"""The Linux boot test (VER-SYS-002): boots a stock Linux kernel on mym to a
shell from an initramfs, runs a fixed script at the prompt, and powers the
machine off, which must make `mym run` exit with status 0. It does so twice,
with the same kernel:

    firmware   under stock OpenSBI, which mym runs as it does any guest
               (BEH-BOOT-005)
    kernel     with no firmware: `mym run --kernel`, where mym starts the
               kernel itself and is its SBI (BEH-BOOT-010, BEH-SBI-001)

Both are handed an initrd and a command line, which the script looks for from
inside the guest (BEH-BOOT-003, BEH-BOOT-006). build_linux.py builds the guest
files.

Each is booted on one hart and on several (--harts). On several the kernel
brings the others up, through the firmware's or mym's hart state management
(BEH-SBI-010), reaches them by IPI and remote fence (BEH-SBI-008,
BEH-SBI-009, BEH-TIME-007), and then runs the shell's work on all of them at
once: harts on parallel threads sharing memory, devices and compiled code
(BEH-ATOM-004, IMP-THR-001, IMP-THR-006, IMP-JIT-023).

    boot_test.py <path to mym> <directory build_linux.py wrote to>

The guest's console is mym's standard input and output. On failure the whole
console is printed.
"""

import argparse
import pathlib
import queue
import re
import subprocess
import sys
import threading
import time

# Where build_linux.py tells OpenSBI the kernel is, what its /init prints, and
# the file of the initrd it writes for this test to hand over.
KERNEL_ADDR = 0x8020_0000
INIT_MARKER = "mym-linux: init"
PROMPT = "mym# "
INITRD_FILE = "/etc/mym-initrd"
INITRD_TEXT = "handed over by mym"

# The command line each boot hands over. It replaces the one the kernel was
# built with, so it names the consoles again; the last word tells the boots
# apart from inside the guest.
COMMAND_LINE = "earlycon=sbi console=ttyS0 mym.boot={boot}"

# Typed first. `r` runs a command between two marker lines, the second with the
# command's exit status. The shell echoes what is typed, so the markers are
# spelled here in a way whose echo is not itself a marker.
MARK = "@@"
SETUP = f'S={MARK}; r() {{ echo ${{S}}B; eval "$1"; echo ${{S}}E$?; }}'
RESULT = re.compile(rf"{MARK}B\r?\n(.*?){MARK}E(\d+)\r?\n", re.DOTALL)

PANIC = re.compile(r"Kernel panic|sbi_trap_error|Oops \[#")


def contains(*words):
    return lambda output: all(word in output for word in words)


def equals(expected):
    return lambda output: output.strip() == expected


def counted(pattern):
    """A /proc/interrupts line whose name, which follows its count for each
    hart, matches the pattern, with counts that come to more than zero."""
    def check(output):
        match = re.search(rf"^\s*\w+:((?:\s+\d+)+)\s+{pattern}", output, re.MULTILINE)
        return match is not None and sum(map(int, match[1].split())) > 0
    return check


# The fixed script: (what is typed, a check of what it prints). Each command
# must also exit with status 0. Nothing here sleeps: on an interpreter a second
# of guest time is a billion instructions.
SCRIPT = [
    # The kernel runs, as the architecture the machine claims to be.
    ("r 'uname -m'", equals("riscv64")),
    # It found an SBI, and mym's extensions in the device tree.
    ("r 'dmesg | grep -c \"SBI specification\"'", equals("1")),
    ("r 'grep isa /proc/cpuinfo'", contains("rv64imafdc", "_zba", "_zbb", "_sstc")),
    # The shell computes, forks and pipes.
    ("r 'echo $((6*7+0x10)) $((1<<40))'", equals("58 1099511627776")),
    ("r 'seq 1 1000 | wc -l'", equals("1000")),
    ("r 'echo mym | sha256sum'",
     contains("be54659739a92f06c3fdfbefc1e89a7ca9375526e2bbd83ea91bd42c3b33c359")),
    # Floating point in user space.
    ("r \"awk 'BEGIN { print sqrt(2) * 1.5 }'\"", equals("2.12132")),
    # A file system in memory holds what is written to it.
    ("r 'grep -c \"^tmpfs /tmp tmpfs\" /proc/mounts'", equals("1")),
    ("r 'echo kept >/tmp/f && cat /tmp/f && rm /tmp/f'", equals("kept")),
    # The timer and the UART interrupt, the latter through the PLIC, source 10:
    # typing this far has needed both.
    ("r 'cat /sys/devices/system/clocksource/clocksource0/current_clocksource'",
     equals("riscv_clocksource")),
    ("r 'grep riscv-timer /proc/interrupts'", counted(r"RISC-V INTC\s+5\s")),
    ("r 'grep ttyS0 /proc/interrupts'", counted(r"SiFive PLIC\s+10\s+\S+\s+ttyS0")),
]


def on_harts(harts):
    """What a boot on that many harts adds to the script."""
    script = [
        # The kernel found every hart and brought it up.
        ("r 'grep -c ^processor /proc/cpuinfo'", equals(str(harts))),
        (f"r 'dmesg | grep -c \"smp: Brought up 1 node, {harts} CPU\"'", equals("1")),
        # Work for every hart at once, which must come to the same on each.
        ("r 'for i in 1 2 3 4 5 6; do (seq 1 20000 | sha256sum >/tmp/s$i) & done; wait; "
         "cat /tmp/s? | sort -u | wc -l; rm /tmp/s?'", equals("1")),
    ]
    if harts > 1:
        # And reached the others to do it.
        script.append(("r 'grep \"Function call\" /proc/interrupts'",
                       counted(r"Function call interrupts")))
    return script


# What each boot adds to the script. The firmware boot found OpenSBI. The
# kernel boot found mym: its version of the specification, its implementation
# ID, and the extensions it has and has not (BEH-SBI-002, BEH-SBI-003); and
# its early console, which is the SBI's debug console (BEH-SBI-006), came up.
BOOT_SCRIPT = {
    "firmware": [
        ("r 'dmesg | grep -c \"SBI implementation ID=0x1 \"'", equals("1")),
    ],
    "kernel": [
        ("r 'dmesg | grep -c \"SBI specification v2.0 detected\"'", equals("1")),
        ("r 'dmesg | grep -c \"SBI implementation ID=0x6d796d \"'", equals("1")),
        ("r 'dmesg | grep -c -E \"SBI (TIME|SRST|DBCN) extension detected\"'", equals("3")),
        # BEH-SBI-008 to 010: what a kernel on several harts needs.
        ("r 'dmesg | grep -c -E \"SBI (IPI|RFENCE|HSM) extension detected\"'", equals("3")),
        ("r 'dmesg | grep -c \"providing IPIs using SBI IPI extension\"'", equals("1")),
        ("r 'dmesg | grep -c -E \"SBI FWFT extension detected\"; true'", equals("0")),
        ("r 'dmesg | grep -c \"bootconsole .sbi0. enabled\"'", equals("1")),
    ],
}


def handed_over(boot):
    """What both boots check of the command line and the initrd."""
    return [
        ("r 'cat /proc/cmdline'", equals(COMMAND_LINE.format(boot=boot))),
        (f"r 'cat {INITRD_FILE}'", equals(INITRD_TEXT)),
    ]


class Failure(Exception):
    pass


class Console:
    """The guest's console: everything mym has written so far, and a position
    in it up to which the test has read."""

    def __init__(self, process, deadline):
        self.process = process
        self.deadline = deadline
        self.text = ""
        self.position = 0
        self.chunks = queue.Queue()
        threading.Thread(target=self.pump, daemon=True).start()

    def pump(self):
        while chunk := self.process.stdout.read1(65536):
            self.chunks.put(chunk)
        self.chunks.put(None)

    def receive(self):
        """Waits for more output. Returns False once mym has closed its end."""
        remaining = self.deadline - time.monotonic()
        if remaining <= 0:
            raise Failure("timed out")
        try:
            chunk = self.chunks.get(timeout=remaining)
        except queue.Empty:
            raise Failure("timed out") from None
        if chunk is None:
            return False
        self.text += chunk.decode("utf-8", "replace")
        return True

    def expect(self, pattern, what):
        """Reads until the pattern appears after the position, and moves the
        position past it."""
        pattern = re.compile(pattern)
        while True:
            if match := pattern.search(self.text, self.position):
                self.position = match.end()
                return match
            if panic := PANIC.search(self.text):
                raise Failure(f"the guest reported '{panic[0]}' while waiting for {what}")
            if not self.receive():
                raise Failure(f"mym exited with status {self.process.wait()} "
                              f"while waiting for {what}")

    def send(self, line):
        self.process.stdin.write(line.encode() + b"\n")
        self.process.stdin.flush()

    def drain(self):
        """Reads to the end of the output and returns mym's exit status."""
        while self.receive():
            pass
        return self.process.wait()


def reach_the_shell(console):
    console.expect(re.escape(INIT_MARKER), "init to start")
    console.expect(re.escape(PROMPT), "the first shell prompt")
    console.send(SETUP)
    console.expect(re.escape(PROMPT), "the shell prompt")


def boot_and_run(console, boot, harts):
    reach_the_shell(console)
    for line, check in SCRIPT + on_harts(harts) + handed_over(boot) + BOOT_SCRIPT[boot]:
        console.send(line)
        result = console.expect(RESULT, f"the result of: {line}")
        output, status = result[1].replace("\r", ""), int(result[2])
        console.expect(re.escape(PROMPT), f"the shell prompt after: {line}")
        if status != 0:
            raise Failure(f"exit status {status} from: {line}")
        if not check(output):
            raise Failure(f"unexpected output {output!r} from: {line}")
        print(f"boot_test: {boot}: ok: {line}", flush=True)
    if boot == "kernel":
        # BEH-SBI-005: Linux reboots through the SBI when there is one, and
        # the machine comes up again as it first did.
        console.send("reboot -f")
        reach_the_shell(console)
        print(f"boot_test: {boot}: ok: reboot -f", flush=True)
    console.send("poweroff -f")
    status = console.drain()
    if status != 0:
        raise Failure(f"mym exited with status {status} after poweroff, not 0")


def run_boot(arguments, boot, harts):
    """Boots once. Returns the failure, or None, and the console's text."""
    guest = arguments.guest
    command = [arguments.mym, "run", "--harts", str(harts)]
    if boot == "firmware":
        command += [str(guest / "fw_jump.elf"), "--raw", f"{KERNEL_ADDR:#x}={guest / 'Image'}"]
    else:
        command += ["--kernel", str(guest / "Image")]
    command += ["--initrd", str(guest / "initrd.cpio"),
                "--append", COMMAND_LINE.format(boot=boot)]
    if arguments.ram is not None:
        command += ["--ram", str(arguments.ram)]
    command += arguments.mym_option

    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT)
    console = Console(process, time.monotonic() + arguments.timeout)
    failure = None
    try:
        boot_and_run(console, boot, harts)
    except Failure as error:
        failure = str(error)
    except BrokenPipeError:
        failure = f"mym exited with status {process.wait()} while being typed to"
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
    return failure, console.text


def main():
    parser = argparse.ArgumentParser(
        description="Boots Linux on mym to a shell, runs a fixed script and powers off, "
                    "under OpenSBI and with no firmware (VER-SYS-002).")
    parser.add_argument("mym", help="the mym executable")
    parser.add_argument("guest", type=pathlib.Path,
                        help="the directory build_linux.py wrote fw_jump.elf, Image and "
                             "initrd.cpio to")
    parser.add_argument("--boot", choices=("firmware", "kernel"), action="append",
                        help="boot only this way (default: both, one after the other)")
    parser.add_argument("--harts", type=int, action="append",
                        help="boot on this many harts (default: on 1, and then on 4)")
    parser.add_argument("--timeout", type=float, default=600,
                        help="seconds allowed for each boot (default %(default)s)")
    parser.add_argument("--ram", type=int, help="RAM in MiB, instead of mym's default")
    parser.add_argument("--mym-option", action="append", default=[], metavar="OPTION",
                        help="another option for `mym run`, such as --mym-option=--tier "
                             "--mym-option=jit")
    parser.add_argument("--show-console", action="store_true",
                        help="print the guest console even when the test passes")
    arguments = parser.parse_args()

    failed = []
    for boot in arguments.boot or ("firmware", "kernel"):
        for harts in arguments.harts or (1, 4):
            name = f"{boot}, {harts} hart{'s' if harts != 1 else ''}"
            start = time.monotonic()
            failure, text = run_boot(arguments, boot, harts)
            elapsed = time.monotonic() - start
            if failure or arguments.show_console:
                print(f"--- guest console, {name} ---")
                print(text.replace("\r\n", "\n"))
                print("--- end of guest console ---")
            if failure:
                failed.append(name)
                print(f"boot_test: {name}: FAILED after {elapsed:.1f} s: {failure}", flush=True)
            else:
                print(f"boot_test: {name}: passed in {elapsed:.1f} s", flush=True)
    if failed:
        sys.exit(f"boot_test: FAILED: {'; '.join(failed)}")


if __name__ == "__main__":
    main()
