#!/usr/bin/env python3
"""Run the riscv-arch-test (ACT4) self-checking ELFs on mym.

Every *.elf under the ELF directory is run with `timeout <seconds> mym run <elf>`.
A test passes when mym exits with code 0 and the guest printed the
"RVCP-SUMMARY: TEST PASSED" line on its console. Failures are printed with
the tail of the guest's console output.

Tests listed in the exclusions file are still run, but their failure does not
make this script fail. An excluded test that passes is reported, so that
stale exclusions get removed. Exclusions that match no ELF are reported too.

Exit status: 0 when every failure is excluded, 1 otherwise, 2 on a usage error.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent.parent
PASS_MARKER = "RVCP-SUMMARY: TEST PASSED"
TIMEOUT_EXIT = 124  # exit status of timeout(1) when the time limit is reached


@dataclass(frozen=True)
class Exclusion:
    requirement: str
    reason: str


@dataclass(frozen=True)
class Result:
    elf: Path
    name: str
    passed: bool
    status: str  # short description of how the run ended
    output: str


def read_exclusions(path: Path) -> dict[str, Exclusion]:
    """Parse lines of the form `<test-name> <requirement-id> <reason>`."""
    exclusions: dict[str, Exclusion] = {}
    if not path.exists():
        return exclusions
    for number, raw in enumerate(path.read_text().splitlines(), start=1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        fields = line.split(None, 2)
        if len(fields) < 3:
            sys.exit(f"{path}:{number}: expected '<test-name> <requirement-id> <reason>'")
        name, requirement, reason = fields
        if name in exclusions:
            sys.exit(f"{path}:{number}: duplicate exclusion for {name}")
        exclusions[name] = Exclusion(requirement, reason)
    return exclusions


def run_one(elf: Path, mym: Path, timeout_exe: str, seconds: int) -> Result:
    command = [timeout_exe, "--kill-after=5", str(seconds), str(mym), "run", str(elf)]
    completed = subprocess.run(
        command,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        check=False,
    )
    output = completed.stdout.decode("utf-8", errors="replace")
    code = completed.returncode
    marker = PASS_MARKER in output
    if code == 0 and marker:
        status = "passed"
    elif code == 0:
        status = "exit code 0 without the pass message"
    elif code == TIMEOUT_EXIT and "RVCP-SUMMARY" not in output:
        # mym clamps guest exit codes to 124, so 124 with a summary line is
        # the guest's own exit code. Without one it is the time limit.
        status = f"no result within {seconds} s (or guest exit code 124)"
    elif code < 0 or code > 125:
        status = f"mym was killed (status {code})"
    elif code == 125:
        status = "mym failed (exit code 125)"
    else:
        status = f"guest exit code {code}"
    return Result(elf, elf.name.removesuffix(".elf"), code == 0 and marker, status, output)


def tail(text: str, lines: int) -> str:
    kept = [line for line in text.splitlines() if line.strip()][-lines:]
    return "\n".join(f"    {line}" for line in kept)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("elf_dir", type=Path, help="directory searched recursively for *.elf (work/mym-rv64/elfs)")
    parser.add_argument(
        "--mym",
        type=Path,
        default=Path(os.environ.get("MYM", REPO / "build" / "release" / "bin" / "mym")),
        help="mym executable (default: $MYM, else build/release/bin/mym)",
    )
    parser.add_argument("--exclusions", type=Path, default=HERE / "exclusions.txt")
    parser.add_argument("--timeout", type=int, default=60, help="seconds allowed per test (default: 60)")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1, help="tests run at once (default: all CPUs)")
    parser.add_argument("--output-lines", type=int, default=12, help="console lines shown per failure (default: 12)")
    arguments = parser.parse_args()

    timeout_exe = shutil.which("timeout")
    if timeout_exe is None:
        print("error: timeout(1) was not found on PATH", file=sys.stderr)
        return 2
    if not arguments.mym.is_file():
        print(f"error: mym executable not found: {arguments.mym}", file=sys.stderr)
        return 2
    elfs = sorted(arguments.elf_dir.rglob("*.elf"))
    if not elfs:
        print(f"error: no *.elf files under {arguments.elf_dir}", file=sys.stderr)
        return 2
    exclusions = read_exclusions(arguments.exclusions)

    with ThreadPoolExecutor(max_workers=max(arguments.jobs, 1)) as pool:
        results = list(pool.map(lambda elf: run_one(elf, arguments.mym, timeout_exe, arguments.timeout), elfs))

    passed = [r for r in results if r.passed]
    failed = [r for r in results if not r.passed]
    unexpected = [r for r in failed if r.name not in exclusions]
    excluded = [r for r in failed if r.name in exclusions]
    stale = [r for r in passed if r.name in exclusions]
    unmatched = sorted(set(exclusions) - {r.name for r in results})

    for result in unexpected:
        print(f"FAIL {result.name}: {result.status}")
        print(f"  {result.elf}")
        if result.output.strip():
            print(tail(result.output, arguments.output_lines))
    for result in excluded:
        exclusion = exclusions[result.name]
        print(f"EXCLUDED {result.name}: {result.status} [{exclusion.requirement}] {exclusion.reason}")
    for result in stale:
        print(f"NOTE {result.name} is excluded but passes; remove it from {arguments.exclusions.name}")
    for name in unmatched:
        print(f"NOTE exclusion {name} matches no ELF")

    print(
        f"{len(results)} tests: {len(passed)} passed, {len(failed)} failed "
        f"({len(excluded)} excluded, {len(unexpected)} unexpected)"
    )
    return 1 if unexpected else 0


if __name__ == "__main__":
    sys.exit(main())
