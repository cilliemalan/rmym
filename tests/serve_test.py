#!/usr/bin/env python3
"""Tests the machine process: starts a real `mym serve` child and drives it
through the control protocol (VER-SYS-004, INT-CLI-002, INT-GEN-002,
INT-PROTO-001, INT-PROTO-002, INT-PROTO-003, INT-PROTO-010). Guest programs are assembled here from
instruction words, so no RISC-V toolchain is needed.

    serve_test.py <path to mym>
"""

import struct
import subprocess
import sys
import threading

MAGIC = 0x314D594D
VERSION = 2
MAX_PAYLOAD = 256 << 20
REPLY = 1

# Message types.
(HELLO, CREATE, DESTROY, LOAD_ELF, LOAD_RAW, SET_ENTRY, RESET, RUN, REQUEST_STOP, UART_WRITE,
 UART_READ, READ_REGISTER, WRITE_REGISTER, READ_CSR, WRITE_CSR, READ_MEMORY, WRITE_MEMORY,
 TRANSLATE, ADD_BREAKPOINT, REMOVE_BREAKPOINT, STEP, SET_TRACE, TRACE_READ, LOAD_INITRD,
 SET_COMMAND_LINE, LOAD_KERNEL, SNAPSHOT, SNAPSHOT_READ, RESTORE) = range(1, 30)

# Statuses and stop reasons, as in mym.h.
OK, INVALID_ARGUMENT, INVALID_STATE, UNSUPPORTED, INVALID_IMAGE = 0, 1, 4, 5, 6
INVALID_SNAPSHOT = 8
STOP_BUDGET, STOP_POWER_OFF, STOP_REQUESTED = 0, 3, 5

RAM_BASE = 0x8000_0000
TIMEOUT = 20  # seconds; nothing here should take a tenth of that


def lui(rd, upper):
    return (upper << 12) | (rd << 7) | 0x37


def addi(rd, rs1, imm):
    return ((imm & 0xfff) << 20) | (rs1 << 15) | (rd << 7) | 0x13


def store(funct3, rs2, rs1):
    return (rs2 << 20) | (rs1 << 15) | (funct3 << 12) | 0x23


SPIN = 0x0000006f  # jal x0, 0
T0, T1, T2 = 5, 6, 7


def words(*instructions):
    return b"".join(struct.pack("<I", word) for word in instructions)


def hello_program(code):
    """Prints "hi" on the UART and powers off with an exit code."""
    value = (code << 16) | 0x3333
    return words(lui(T2, 0x10000),
                 addi(T1, 0, ord("h")), store(0, T1, T2),
                 addi(T1, 0, ord("i")), store(0, T1, T2),
                 lui(T0, 0x100), lui(T1, (value + 0x800) >> 12), addi(T1, T1, value & 0xfff),
                 store(2, T1, T0))


def kernel(code, load_offset=0x1000):
    """A kernel for a kernel boot: the RISC-V boot image header, which begins
    with a jump over itself, and then the given code."""
    jump_over = 0x0400006f  # jal x0, 64
    header = struct.pack("<IIQQQI4xQ8s4s4x", jump_over, 0, load_offset, 0, 0, 2, 0,
                         b"RISCV\0\0\0", b"RSC\x05")
    assert len(header) == 64
    return header + code


def greeting_kernel_words():
    """Writes 'K' to the SBI's debug console, then shuts down through the SBI."""
    A0, A1, A6, A7 = 10, 11, 16, 17
    ECALL = 0x00000073
    return [lui(A7, 0x44424), addi(A7, A7, 0x34e), addi(A6, 0, 2), addi(A0, 0, ord("K")), ECALL,
            lui(A7, 0x53525), addi(A7, A7, 0x354), addi(A6, 0, 0), addi(A0, 0, 0),
            addi(A1, 0, 0), ECALL, 0x0000006f]


class Child:
    """A `mym serve` process and the frames that go to and from it."""

    def __init__(self, mym):
        self.process = subprocess.Popen([mym, "serve"], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.sequence = 0

    def send(self, kind, payload=b"", flags=0, length=None):
        self.sequence += 1
        header = struct.pack("<IHHI", len(payload) if length is None else length, kind, flags,
                             self.sequence)
        self.process.stdin.write(header + payload)
        self.process.stdin.flush()
        return self.sequence

    def read(self, size):
        data = b""
        while len(data) < size:
            chunk = self.process.stdout.read(size - len(data))
            if not chunk:
                raise EOFError(f"mym closed its output after {len(data)} of {size} bytes")
            data += chunk
        return data

    def receive(self):
        """Returns (type, flags, sequence, status, rest of the payload)."""
        length, kind, flags, sequence = struct.unpack("<IHHI", self.read(12))
        payload = self.read(length)
        if length < 4:
            raise ValueError("a reply without a status")
        return kind, flags, sequence, struct.unpack_from("<I", payload)[0], payload[4:]

    def call(self, kind, payload=b""):
        """Sends a request and returns (status, rest of the reply), checking
        that the reply is this request's."""
        sent = self.send(kind, payload)
        reply_kind, flags, sequence, status, rest = self.receive()
        if (reply_kind, flags, sequence) != (kind, REPLY, sent):
            raise ValueError(f"reply {reply_kind}/{flags}/{sequence} to request {kind}/{sent}")
        return status, rest

    def start(self, ram_mib=1):
        """The handshake and a machine."""
        status, _ = self.call(HELLO, struct.pack("<II", MAGIC, VERSION))
        if status == OK:
            status, _ = self.call(CREATE, struct.pack("<IIQIIII", 1, 100, ram_mib, 0, 0, 0, 0))
        if status != OK:
            raise ValueError(f"cannot start: status {status}")

    def finish(self):
        """Closes the child's input and returns its exit status."""
        self.process.stdin.close()
        return self.process.wait(timeout=TIMEOUT)

    def kill(self):
        self.process.kill()
        self.process.wait()


class Tests:
    def __init__(self, mym):
        self.mym = mym
        self.failures = 0

    def check(self, name, condition, detail=""):
        if condition:
            print(f"ok   {name}")
        else:
            self.failures += 1
            print(f"FAIL {name}{': ' + str(detail) if detail else ''}")

    def run(self, test):
        child = Child(self.mym)
        watchdog = threading.Timer(TIMEOUT, child.kill)
        watchdog.start()
        try:
            test(child)
        except Exception as error:  # a broken conversation is a failed test
            self.check(test.__name__, False, repr(error))
        finally:
            watchdog.cancel()
            child.kill()
            stderr = child.process.stderr.read()
            if stderr:
                print(f"     stderr: {stderr!r}")

    # INT-PROTO-004, INT-PROTO-005.
    def handshake(self, child):
        status, _ = child.call(RUN, struct.pack("<Q", 1))
        self.check("a request before the handshake is refused", status == INVALID_STATE, status)
        status, rest = child.call(HELLO, struct.pack("<II", MAGIC, VERSION))
        magic, version = struct.unpack_from("<II", rest)
        self.check("handshake", (status, magic, version) == (OK, MAGIC, VERSION), (status, rest))
        expected = subprocess.run([self.mym, "--version"], capture_output=True).stdout
        self.check("the handshake names the library version",
                   b"mym " + rest[8:] == expected.strip(), rest[8:])
        self.check("end of input ends the process", child.finish() == 0)

    def refuses_another_version(self, child):
        status, rest = child.call(HELLO, struct.pack("<II", MAGIC, VERSION + 1))
        self.check("another protocol version is refused",
                   status == UNSUPPORTED and struct.unpack_from("<II", rest) == (MAGIC, VERSION),
                   (status, rest))
        self.check("and the process exits", child.process.wait(timeout=TIMEOUT) == 0)

    # INT-GEN-001, INT-PROTO-009, INT-PROTO-012: a whole run through the protocol.
    def runs_a_guest(self, child):
        child.start()
        status, _ = child.call(CREATE, struct.pack("<IIQIIII", 1, 100, 1, 0, 0, 0, 0))
        self.check("a second machine is refused", status == INVALID_STATE, status)
        status, _ = child.call(LOAD_RAW, struct.pack("<Q", RAM_BASE) + hello_program(7))
        self.check("load a raw image", status == OK, status)
        status, rest = child.call(RUN, struct.pack("<Q", 1000))
        reason, hart, code, _, ticks = struct.unpack("<IIIIQ", rest)
        self.check("run to power-off", (status, reason, code) == (OK, STOP_POWER_OFF, 7),
                   (status, reason, code, ticks))
        status, rest = child.call(UART_READ, struct.pack("<I", 100))
        self.check("the guest's output", (status, rest) == (OK, b"hi"), (status, rest))
        status, rest = child.call(READ_REGISTER, struct.pack("<II", 0, T2))
        self.check("read a register", (status, rest) == (OK, struct.pack("<Q", 0x1000_0000)),
                   (status, rest))
        status, rest = child.call(READ_MEMORY, struct.pack("<QI", RAM_BASE, 4))
        self.check("read memory", (status, rest) == (OK, words(lui(T2, 0x10000))), (status, rest))
        status, _ = child.call(DESTROY)
        self.check("destroy", status == OK, status)
        self.check("the process exits once its machine is destroyed",
                   child.process.wait(timeout=TIMEOUT) == 0)

    # INT-SNAP-001, INT-SNAP-005, INT-PROTO-011: one machine process takes a
    # snapshot, which is collected from it in pieces, and another is given it
    # in pieces and has the machine from then on.
    def snapshots_and_restores(self, child):
        child.start()
        status, _ = child.call(LOAD_RAW, struct.pack("<Q", RAM_BASE) + hello_program(7))
        self.check("load a raw image", status == OK, status)
        status, rest = child.call(SNAPSHOT)
        size = struct.unpack("<Q", rest)[0] if len(rest) == 8 else None
        self.check("take a snapshot", status == OK and size, (status, rest))
        snapshot = b""
        while True:
            status, rest = child.call(SNAPSHOT_READ, struct.pack("<I", 1500))
            if status != OK or not rest:
                break
            snapshot += rest
        self.check("collect it in pieces", status == OK and len(snapshot) == size,
                   (status, len(snapshot), size))

        other = Child(self.mym)
        try:
            status, _ = other.call(HELLO, struct.pack("<II", MAGIC, VERSION))
            self.check("the other process's handshake", status == OK, status)
            status, _ = other.call(RESTORE, struct.pack("<IIII", 0, 0, 1, 0) + b"not a snapshot")
            self.check("what is not a snapshot is refused", status == INVALID_SNAPSHOT, status)
            half = len(snapshot) // 2
            status, _ = other.call(RESTORE, struct.pack("<IIII", 0, 0, 0, 0) + snapshot[:half])
            self.check("the first piece is taken", status == OK, status)
            status, _ = other.call(RUN, struct.pack("<Q", 1))
            self.check("and makes no machine yet", status == INVALID_STATE, status)
            status, _ = other.call(RESTORE, struct.pack("<IIII", 0, 0, 1, 0) + snapshot[half:])
            self.check("the last piece makes the machine", status == OK, status)
            status, _ = other.call(CREATE, struct.pack("<IIQIIII", 1, 100, 1, 0, 0, 0, 0))
            self.check("which is the process's one machine", status == INVALID_STATE, status)
            status, rest = other.call(RUN, struct.pack("<Q", 1000))
            reason, _, code, _, _ = struct.unpack("<IIIIQ", rest)
            self.check("it runs as the original would",
                       (status, reason, code) == (OK, STOP_POWER_OFF, 7), (status, reason, code))
            status, rest = other.call(UART_READ, struct.pack("<I", 100))
            self.check("and prints what it would", (status, rest) == (OK, b"hi"), (status, rest))
        finally:
            other.kill()
        status, rest = child.call(RUN, struct.pack("<Q", 1000))
        reason, _, code, _, _ = struct.unpack("<IIIIQ", rest)
        self.check("the original is as it was",
                   (status, reason, code) == (OK, STOP_POWER_OFF, 7), (status, reason, code))

    # INT-OP-005, BEH-BOOT-007, BEH-SBI-001: a kernel boot with no firmware, in
    # which the machine process is the kernel's SBI.
    def boots_a_kernel(self, child):
        child.start()
        image = kernel(words(*greeting_kernel_words()))
        status, _ = child.call(LOAD_KERNEL, image[:-1][:60])
        self.check("what is not a kernel is refused", status == INVALID_IMAGE, status)
        status, _ = child.call(LOAD_KERNEL, image)
        self.check("load a kernel", status == OK, status)
        status, _ = child.call(SET_ENTRY, struct.pack("<Q", RAM_BASE))
        self.check("a kernel boot has no stated entry point", status == INVALID_STATE, status)
        _, rest = child.call(READ_REGISTER, struct.pack("<II", 0, 64))
        self.check("the hart is at the kernel", rest == struct.pack("<Q", RAM_BASE + 0x1000), rest)
        status, rest = child.call(RUN, struct.pack("<Q", 1000))
        reason, _, code, _, _ = struct.unpack("<IIIIQ", rest)
        self.check("the kernel shuts down through the SBI",
                   (status, reason, code) == (OK, STOP_POWER_OFF, 0), (status, reason, code))
        status, rest = child.call(UART_READ, struct.pack("<I", 100))
        self.check("after writing to the SBI's console", (status, rest) == (OK, b"K"),
                   (status, rest))

    # INT-OP-004, BEH-BOOT-003, BEH-BOOT-006: the initrd and the command line
    # reach guest memory, where the device tree the hart is handed says.
    def initrd_and_command_line(self, child):
        child.start()
        initrd = bytes(range(1, 201))
        status, _ = child.call(LOAD_INITRD, initrd)
        self.check("load an initrd", status == OK, status)
        status, _ = child.call(SET_COMMAND_LINE, b"console=ttyS0 mym.test=1")
        self.check("set the command line", status == OK, status)
        _, rest = child.call(READ_REGISTER, struct.pack("<II", 0, 11))
        tree = struct.unpack("<Q", rest)[0]
        _, header = child.call(READ_MEMORY, struct.pack("<QI", tree, 8))
        magic, size = struct.unpack(">II", header)
        _, blob = child.call(READ_MEMORY, struct.pack("<QI", tree, size))
        self.check("the hart is handed a device tree", magic == 0xd00dfeed, hex(magic))
        self.check("which carries the command line", b"console=ttyS0 mym.test=1\0" in blob)
        start = (tree - len(initrd)) & ~0xfff
        self.check("and says where the initrd is",
                   struct.pack(">Q", start) in blob
                   and struct.pack(">Q", start + len(initrd)) in blob)
        status, rest = child.call(READ_MEMORY, struct.pack("<QI", start, len(initrd)))
        self.check("where it is", (status, rest) == (OK, initrd), status)
        status, _ = child.call(LOAD_INITRD, b"\0" * (2 << 20))
        self.check("an initrd larger than RAM is refused", status == INVALID_IMAGE, status)
        status, _ = child.call(SET_COMMAND_LINE, b"a\0b")
        self.check("a command line with a NUL in it is refused", status == INVALID_ARGUMENT,
                   status)
        child.call(RUN, struct.pack("<Q", 1))
        status, _ = child.call(LOAD_INITRD, initrd)
        self.check("neither is taken once the machine has run", status == INVALID_STATE, status)

    # INT-PROTO-007, INT-PROTO-011.
    def malformed_frames(self, child):
        child.start()
        status, _ = child.call(RUN, b"\x01")
        self.check("a short payload is an error", status == INVALID_ARGUMENT, status)
        status, _ = child.call(99)
        self.check("an unknown type is an error", status == UNSUPPORTED, status)
        status, _ = child.call(0)
        self.check("type 0 is an error", status == UNSUPPORTED, status)

        sent = child.send(RESET, flags=REPLY)
        _, _, sequence, status, _ = child.receive()
        self.check("a reply sent as a request is an error",
                   (sequence, status) == (sent, INVALID_ARGUMENT), status)

        # A frame longer than the limit is refused before its payload arrives,
        # and the payload is then passed over.
        junk = b"\xff" * 4096
        sent = child.send(LOAD_ELF, junk, length=MAX_PAYLOAD + len(junk))
        kind, _, sequence, status, _ = child.receive()
        self.check("a frame that is too long is an error",
                   (kind, sequence, status) == (LOAD_ELF, sent, INVALID_ARGUMENT), status)
        self.check("and the process survives it", child.process.poll() is None)

    def recovers_after_a_long_frame(self, child):
        child.start()
        # The whole of an over-long frame, sent in pieces: the next request is
        # understood, which shows the payload was passed over exactly.
        size = MAX_PAYLOAD + 5
        child.sequence += 1
        child.process.stdin.write(struct.pack("<IHHI", size, LOAD_ELF, 0, child.sequence))
        block = b"\x00" * (1 << 20)
        remaining = size
        while remaining:
            piece = block[:remaining]
            child.process.stdin.write(piece)
            remaining -= len(piece)
        child.process.stdin.flush()
        _, _, _, status, _ = child.receive()
        self.check("a long frame is refused", status == INVALID_ARGUMENT, status)
        status, rest = child.call(READ_REGISTER, struct.pack("<II", 0, 10))
        self.check("and the next request is understood", (status, len(rest)) == (OK, 8),
                   (status, rest))

    # INT-PROTO-006, INT-RUN-002.
    def stop_during_a_run(self, child):
        child.start()
        child.call(LOAD_RAW, struct.pack("<Q", RAM_BASE) + words(SPIN))
        long_run = child.send(RUN, struct.pack("<Q", 1 << 50))  # far longer than the timeout
        stop = child.send(REQUEST_STOP)
        kind, _, sequence, status, rest = child.receive()
        reason = struct.unpack_from("<I", rest)[0] if len(rest) >= 4 else None
        self.check("a stop request ends the run in progress",
                   (kind, sequence, status, reason) == (RUN, long_run, OK, STOP_REQUESTED),
                   (kind, sequence, status, reason))
        kind, _, sequence, status, _ = child.receive()
        self.check("and is replied to after the run",
                   (kind, sequence, status) == (REQUEST_STOP, stop, OK), (kind, sequence, status))
        status, rest = child.call(RUN, struct.pack("<Q", 3))
        self.check("the next run is not stopped",
                   (status, struct.unpack_from("<I", rest)[0]) == (OK, STOP_BUDGET), (status, rest))

    # INT-PROTO-001, INT-PROTO-012.
    def closed_pipe_during_a_run(self, child):
        child.start()
        child.call(LOAD_RAW, struct.pack("<Q", RAM_BASE) + words(SPIN))
        child.send(RUN, struct.pack("<Q", 1 << 50))
        self.check("closing the pipe ends a run and the process", child.finish() == 0)

    def closed_pipe_inside_a_frame(self, child):
        child.start()
        child.send(LOAD_RAW, b"\x00" * 10, length=1000)
        self.check("closing the pipe inside a frame ends the process", child.finish() == 0)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    tests = Tests(sys.argv[1])
    for test in (tests.handshake, tests.refuses_another_version, tests.runs_a_guest,
                 tests.snapshots_and_restores, tests.boots_a_kernel,
                 tests.initrd_and_command_line,
                 tests.malformed_frames, tests.recovers_after_a_long_frame,
                 tests.stop_during_a_run, tests.closed_pipe_during_a_run,
                 tests.closed_pipe_inside_a_frame):
        tests.run(test)
    print(f"{tests.failures} failures")
    return 1 if tests.failures else 0


if __name__ == "__main__":
    sys.exit(main())
