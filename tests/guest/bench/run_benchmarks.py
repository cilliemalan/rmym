#!/usr/bin/env python3
"""Runs the benchmarks and reports guest instructions per host second for each
(VER-PERF-001): the integer, floating-point and memory-heavy workloads in this
directory, and the Linux boot when its two files are given.

    run_benchmarks.py --harness build/release/bin/mymharness \\
        --programs build/release/guests/bench [--linux fw_jump.elf Image]

Each is run --repeat times and the fastest run is reported, since what slows a
run down is the host doing something else. Benchmarks do not gate changes
(VER-PERF-002): this fails only if a benchmark does not run to its end with
the right checksum. Use a release build.
"""

import argparse
import json
import pathlib
import re
import subprocess
import sys

WORKLOADS = ["integer", "float", "memory"]
# Guest time for the Linux boot: enough to reach the shell and go idle, which
# takes about 40 million instructions. The time after that costs nothing.
LINUX_TICKS = 2_000_000
LINUX_KERNEL_ADDRESS = 0x8020_0000
RESULT = re.compile(r"retired=(\d+) seconds=([0-9.]+)")


def measure(command, repeat):
    """Returns (instructions retired, seconds of the fastest run)."""
    best = None
    for _ in range(repeat):
        ran = subprocess.run(command, capture_output=True, text=True)
        match = RESULT.search(ran.stdout)
        if ran.returncode != 0 or not match:
            sys.exit(f"{' '.join(map(str, command))}: {ran.stderr.strip() or ran.stdout.strip()}")
        retired, seconds = int(match[1]), float(match[2])
        if best is not None and retired != best[0]:
            sys.exit(f"{command[2]}: retired {retired} instructions, then {best[0]}")
        if best is None or seconds < best[1]:
            best = (retired, seconds)
    return best


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--harness", required=True, help="path to mymharness")
    parser.add_argument("--programs", required=True, type=pathlib.Path,
                        help="directory build_benchmarks.py wrote")
    parser.add_argument("--linux", nargs=2, metavar=("FIRMWARE", "KERNEL"),
                        help="OpenSBI's fw_jump.elf and the kernel Image")
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--json", type=pathlib.Path, help="also write the results here")
    parser.add_argument("--markdown", type=pathlib.Path,
                        help="also append the results here as a table")
    args = parser.parse_args()

    commands = {name: [args.harness, "bench", str(args.programs / name)] for name in WORKLOADS}
    if args.linux:
        commands["linux boot"] = [
            args.harness, "bench", args.linux[0],
            "--raw", f"{LINUX_KERNEL_ADDRESS:#x}={args.linux[1]}", "--ticks", str(LINUX_TICKS)]

    results = []
    for name, command in commands.items():
        retired, seconds = measure(command, args.repeat)
        results.append({"benchmark": name, "tier": "interpreter", "instructions": retired,
                        "seconds": seconds, "instructions_per_second": retired / seconds})

    rows = ["| Benchmark | Tier | Instructions | Seconds | Million per second |",
            "|---|---|---:|---:|---:|"]
    rows += [f"| {r['benchmark']} | {r['tier']} | {r['instructions']:,} | {r['seconds']:.3f} "
             f"| {r['instructions_per_second'] / 1e6:.1f} |" for r in results]
    table = "\n".join(rows) + "\n"
    print(table, end="")
    if args.json:
        args.json.write_text(json.dumps(results, indent=2) + "\n")
    if args.markdown:
        with args.markdown.open("a") as out:
            out.write(table)


if __name__ == "__main__":
    main()
