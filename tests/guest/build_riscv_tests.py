#!/usr/bin/env python3
"""Builds the guest test programs for mym (VER-SUITE-001, VER-DIFF-005,
VER-CI-001): the upstream riscv-tests ISA suite, and mym's own programs in
tests/guest/programs for cases the suite misses.

The suite's sources are used unmodified, with its own `p` environment and
linker script, which mym's own programs use too. Clang and LLD are the cross
toolchain, so no RISC-V GCC is needed. Each upstream test becomes
<out>/<suite>-p-<name>, and each of mym's <out>/mym-p-<name>.
"""

import argparse
import concurrent.futures
import pathlib
import subprocess
import sys

# The suites that cover what mym implements (BEH-ISA-001, BEH-ISA-002,
# BEH-ISA-004, IMP-INT-001), and the -march each needs.
BASE = "rv64gc"
SUITES = {
    "rv64ui": BASE,
    "rv64um": BASE,
    "rv64ua": BASE,
    "rv64uf": BASE,
    "rv64ud": BASE,
    "rv64uc": BASE,
    "rv64mi": BASE,
    "rv64uzba": BASE + "_zba",
    "rv64uzbb": BASE + "_zbb",
    "rv64uzbc": BASE + "_zbc",
    "rv64uzbs": BASE + "_zbs",
}


HERE = pathlib.Path(__file__).resolve().parent
OWN_PROGRAMS = HERE / "programs"
OWN_MARCH = BASE + "_zba_zbb_zbc_zbs"


def build(cc, tests, out, suite, march, source):
    target = out / f"{suite}-p-{source.stem}"
    command = [
        cc,
        "--target=riscv64-unknown-elf",
        f"-march={march}",
        "-mabi=lp64d",
        "-mcmodel=medany",
        "-static",
        "-nostdlib",
        "-fuse-ld=lld",
        "-Wl,--build-id=none",
        f"-I{tests / 'env' / 'p'}",
        f"-I{tests / 'isa' / 'macros' / 'scalar'}",
        f"-T{tests / 'env' / 'p' / 'link.ld'}",
        str(source),
        "-o",
        str(target),
    ]
    result = subprocess.run(command, capture_output=True, text=True)
    return target.name, result.returncode, result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--riscv-tests", required=True, type=pathlib.Path,
                        help="checkout of riscv-tests with its env submodule")
    parser.add_argument("--out", required=True, type=pathlib.Path)
    parser.add_argument("--cc", default="clang")
    args = parser.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    jobs = []
    with concurrent.futures.ThreadPoolExecutor() as pool:
        for suite, march in SUITES.items():
            for source in sorted((args.riscv_tests / "isa" / suite).glob("*.S")):
                jobs.append(pool.submit(build, args.cc, args.riscv_tests, args.out,
                                        suite, march, source))
        for source in sorted(OWN_PROGRAMS.glob("*.S")):
            jobs.append(pool.submit(build, args.cc, args.riscv_tests, args.out,
                                    "mym", OWN_MARCH, source))
    failed = 0
    for job in jobs:
        name, code, stderr = job.result()
        if code != 0:
            failed += 1
            print(f"FAILED to build {name}:\n{stderr}", file=sys.stderr)
    print(f"built {len(jobs) - failed} of {len(jobs)} tests into {args.out}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
