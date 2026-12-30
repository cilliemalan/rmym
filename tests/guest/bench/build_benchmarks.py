#!/usr/bin/env python3
"""Builds the benchmark programs (VER-PERF-001) with Clang and LLD as the
cross toolchain (VER-CI-001). Each becomes <out>/<name>.

    build_benchmarks.py --cc clang-22 --out build/release/guests/bench
"""

import argparse
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
WORKLOADS = ["integer", "float", "memory"]

# -ffp-contract=off: the floating-point workload's checksum is only the same
# everywhere if the compiler fuses nothing the source does not.
FLAGS = [
    "--target=riscv64-unknown-elf",
    "-march=rv64gc",
    "-mabi=lp64d",
    "-mcmodel=medany",
    "-mno-relax",
    "-static",
    "-nostdlib",
    "-ffreestanding",
    "-fno-pic",
    "-fno-math-errno",
    "-ffp-contract=off",
    "-O2",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-fuse-ld=lld",
    "-Wl,--build-id=none",
    f"-T{HERE / 'link.ld'}",
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=pathlib.Path)
    parser.add_argument("--cc", default="clang")
    args = parser.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    for workload in WORKLOADS:
        command = [args.cc, *FLAGS, str(HERE / "start.S"), str(HERE / "runtime.c"),
                   str(HERE / f"{workload}.c"), "-o", str(args.out / workload)]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode != 0:
            sys.exit(f"{workload}: {result.stderr}")
    print(f"built {len(WORKLOADS)} benchmark programs in {args.out}")


if __name__ == "__main__":
    main()
