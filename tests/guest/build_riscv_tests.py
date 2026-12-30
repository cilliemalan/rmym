#!/usr/bin/env python3
"""Builds the guest test programs for mym (VER-SUITE-001, VER-DIFF-005,
VER-CI-001): the upstream riscv-tests ISA suite, mym's own programs in
tests/guest/programs for cases the suite misses, and the test kernel in
tests/guest/kernel (VER-SYS-001).

The suite's sources are used unmodified, with its own `p` and `v` environments
and linker scripts; mym's own programs use `p`. Clang and LLD are the cross
toolchain, so no RISC-V GCC is needed. Each upstream test becomes
<out>/<suite>-<environment>-<name>, and each of mym's <out>/mym-p-<name>.
"""

import argparse
import concurrent.futures
import pathlib
import subprocess
import sys

# The suites that cover what mym implements (BEH-ISA-001, BEH-ISA-002,
# BEH-ISA-003, BEH-ISA-004, IMP-INT-001), and the -march each needs. A suite may name the only tests of
# it that apply.
BASE = "rv64gc"
SUITES = {
    "rv64ui": BASE,
    "rv64um": BASE,
    "rv64ua": BASE,
    "rv64uf": BASE,
    "rv64ud": BASE,
    "rv64uc": BASE,
    "rv64mi": BASE,
    "rv64si": BASE,
    "rv64uzba": BASE + "_zba",
    "rv64uzbb": BASE + "_zbb",
    "rv64uzbc": BASE + "_zbc",
    "rv64uzbs": BASE + "_zbs",
    "rv64uzbkb": BASE + "_zbkb",
    "rv64uzbkx": BASE + "_zbkx",
    "rv64uzknd": BASE + "_zknd",
    "rv64uzkne": BASE + "_zkne",
    "rv64uzknh": BASE + "_zknh",
    "rv64uzfa": BASE + "_zfa",
    "rv64uzfh": BASE + "_zfhmin",
    "rv64uzicond": BASE + "_zicond",
    "rv64uzcb": BASE + "_zcb_zba_zbb",
    "rv64mzicbo": BASE + "_zicboz",
}
# Zfhmin is the loads, stores, moves and conversions of Zfh. Of the upstream
# tests only this one stays within it; tests/guest/programs has the rest.
ONLY = {"rv64uzfh": {"ldst"}}
# The suites that run in user mode, and so also in the `v` environment, which
# puts them under Sv39 paging with a small supervisor (VER-SUITE-001).
VIRTUAL = [suite for suite in SUITES if suite.startswith("rv64u")]

HERE = pathlib.Path(__file__).resolve().parent
OWN_PROGRAMS = HERE / "programs"
KERNEL = HERE / "kernel"
OWN_MARCH = (BASE + "_zba_zbb_zbc_zbs_zbkb_zbkx_zknd_zkne_zknh_zfa_zfhmin_zicond_zcb"
             "_zicbom_zicboz_zawrs_zimop_zcmop")

COMMON = [
    "--target=riscv64-unknown-elf",
    "-mabi=lp64d",
    "-mcmodel=medany",
    "-static",
    "-nostdlib",
    "-fuse-ld=lld",
    "-Wl,--build-id=none",
]


def build(cc, tests, out, suite, march, source, environment="p"):
    target = out / f"{suite}-{environment}-{source.stem}"
    env = tests / "env" / environment
    command = [cc, *COMMON, f"-march={march}", f"-I{env}",
               f"-I{tests / 'isa' / 'macros' / 'scalar'}", f"-T{env / 'link.ld'}"]
    if environment == "v":
        # The supervisor of the `v` environment is C, built with each test.
        # ENTROPY seeds which pages it evicts; fixed, so builds are repeatable.
        command += ["-DENTROPY=0x5eed", "-ffreestanding", "-fno-builtin", "-O2", "-std=gnu99",
                    "-fno-pic", "-Wno-everything", f"-I{HERE / 'libc'}",
                    str(env / "entry.S"), str(env / "vm.c"), str(env / "string.c")]
    command += [str(source), "-o", str(target)]
    result = subprocess.run(command, capture_output=True, text=True)
    return target.name, result.returncode, result.stderr


def build_kernel(cc, out):
    """Builds the test kernel (VER-SYS-001), which is C and its own start-up
    code, and reports through the power device rather than `tohost`."""
    target = out / "mym-s-kernel"
    command = [cc, *COMMON, "-march=rv64gc_sstc", "-ffreestanding", "-fno-builtin", "-fno-pic",
               "-O1", "-Wall", "-Wextra", "-Werror", f"-T{KERNEL / 'link.ld'}",
               str(KERNEL / "entry.S"), str(KERNEL / "kernel.c"), "-o", str(target)]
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
                if suite in ONLY and source.stem not in ONLY[suite]:
                    continue
                jobs.append(pool.submit(build, args.cc, args.riscv_tests, args.out,
                                        suite, march, source))
                if suite in VIRTUAL:
                    jobs.append(pool.submit(build, args.cc, args.riscv_tests, args.out,
                                            suite, march, source, "v"))
        for source in sorted(OWN_PROGRAMS.glob("*.S")):
            jobs.append(pool.submit(build, args.cc, args.riscv_tests, args.out,
                                    "mym", OWN_MARCH, source))
        jobs.append(pool.submit(build_kernel, args.cc, args.out))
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
