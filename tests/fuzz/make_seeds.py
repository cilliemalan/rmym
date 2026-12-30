#!/usr/bin/env python3
"""Writes a seed corpus for each fuzzing target that needs one (VER-FUZZ-001):
inputs that are well-formed, for the fuzzer to start from. Without them it
would spend its time finding out what an ELF header or a frame looks like.

    make_seeds.py <directory>      writes <directory>/<target>/<seed>
"""

import pathlib
import struct
import sys

RAM_BASE = 0x8000_0000

# A guest: store a byte to the UART, read a CSR, trap, and spin.
CODE = struct.pack(
    "<8I",
    0x100002b7,  # lui   t0, 0x10000
    0x04100313,  # li    t1, 'A'
    0x00628023,  # sb    t1, 0(t0)
    0x34202573,  # csrr  a0, mcause
    0x00a5a023,  # sw    a0, 0(a1)
    0x02b50533,  # mul   a0, a0, a1
    0x00000073,  # ecall
    0x0000006f,  # j     .
)


def elf(code):
    """A 64-bit RISC-V executable with one loadable segment."""
    header_size, program_header_size = 64, 56
    offset = header_size + program_header_size
    header = struct.pack(
        "<4sBBBBB7xHHIQQQIHHHHHH",
        b"\x7fELF", 2, 1, 1, 0, 0,       # 64-bit, little-endian, version 1
        2, 243, 1,                       # executable, RISC-V
        RAM_BASE, header_size, 0, 0,     # entry, program headers, no sections
        header_size, program_header_size, 1, 64, 0, 0)
    segment = struct.pack(
        "<IIQQQQQQ", 1, 7, offset, RAM_BASE, RAM_BASE, len(code), len(code) + 64, 4096)
    return header + segment + code


def frame(kind, payload=b""):
    """A request of the control protocol: length, type, flags, sequence."""
    return struct.pack("<IHHI", len(payload), kind, 0, 1) + payload


def protocol():
    """A conversation that loads the guest and looks at it."""
    load_raw, run, uart_read, read_register, write_register = 5, 8, 11, 12, 13
    read_csr, read_memory, write_memory, translate, add_breakpoint, step = 14, 16, 17, 18, 19, 21
    set_trace, trace_read = 22, 23
    return b"".join([
        frame(load_raw, struct.pack("<Q", RAM_BASE) + CODE),
        frame(add_breakpoint, struct.pack("<IQ", 0, RAM_BASE + 8)),
        frame(run, struct.pack("<Q", 1)),
        frame(set_trace, struct.pack("<I", 1)),
        frame(step, struct.pack("<I", 0)),
        frame(trace_read, struct.pack("<I", 4096)),
        frame(uart_read, struct.pack("<I", 16)),
        frame(read_register, struct.pack("<II", 0, 10)),
        frame(write_register, struct.pack("<IIQ", 0, 10, 5)),
        frame(read_csr, struct.pack("<II", 0, 0x300)),
        frame(read_memory, struct.pack("<QI", RAM_BASE, 16)),
        frame(write_memory, struct.pack("<Q", RAM_BASE + 64) + b"\x13\x00\x00\x00"),
        frame(translate, struct.pack("<IQI", 0, RAM_BASE, 1)),
    ])


def virtio(write=False):
    """What a driver does to read a sector of a disk, or to write one: fuzz_virtio.cpp says
    what the commands are. The queue's descriptors are at the start of the
    memory they store to, the ring of available buffers a page on, and the
    header, the data and the status of the request after those."""
    def store(offset, content):
        return struct.pack("<BHB", 1, offset, len(content)) + content

    def register(offset, value):
        return struct.pack("<BBI", 0, offset // 4, value)

    header, data, status = 0x4000, 0x5000, 0x6000
    base = RAM_BASE + 0x2_0000
    next_flag, write_flag = 1, 2
    return b"".join([
        store(header, struct.pack("<IIQ", 1 if write else 0, 0, 3)),  # sector 3
        store(0, struct.pack("<QIHH", base + header, 16, next_flag, 1)),
        store(16, struct.pack("<QIHH", base + data, 512,
                              next_flag | (0 if write else write_flag), 2)),
        store(32, struct.pack("<QIHH", base + status, 1, write_flag, 0)),
        store(0x1000, struct.pack("<HHH", 0, 1, 0)),  # one chain available: 0
        register(0x50, 0),                            # notify the queue
        register(0x64, 1),                            # acknowledge the interrupt
        register(0x70, 0),                            # reset
    ])


def container():
    """A layer of a container image, as fuzz_container reads one: a tar
    archive, plain and in gzip, with the kinds of entry a layer has."""
    import gzip
    import io
    import tarfile
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w", format=tarfile.PAX_FORMAT) as tar:
        def add(name, kind=tarfile.REGTYPE, data=b"", link="", pax=None):
            info = tarfile.TarInfo(name)
            info.type, info.size, info.linkname = kind, len(data), link
            info.pax_headers = pax or {}
            tar.addfile(info, io.BytesIO(data))
        add("bin", tarfile.DIRTYPE)
        add("bin/tool", data=b"tool", pax={"SCHILY.xattr.user.note": "n"})
        add("bin/also", tarfile.LNKTYPE, link="bin/tool")
        add("lib", tarfile.SYMTYPE, link="usr/lib")
        add("bin/.wh.gone")
        add("etc/.wh..wh..opq")
        add("d" * 120 + "/" + "f" * 80, data=b"long")
    return {"layer": out.getvalue(), "gzip": gzip.compress(out.getvalue(), mtime=0),
            "json": b'{"architecture":"riscv64","config":{"Env":["A=b"],"Cmd":null}}'}


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    seeds = {
        "fuzz_decode": {"words": CODE},
        "fuzz_elf": {"minimal": elf(CODE)},
        "fuzz_guest": {"guest": CODE},
        "fuzz_protocol": {"conversation": protocol()},
        "fuzz_virtio": {"read": virtio(), "write": virtio(write=True)},
        "fuzz_container": container(),
    }
    for target, files in seeds.items():
        directory = pathlib.Path(sys.argv[1]) / target
        directory.mkdir(parents=True, exist_ok=True)
        for name, content in files.items():
            (directory / name).write_bytes(content)


if __name__ == "__main__":
    main()
