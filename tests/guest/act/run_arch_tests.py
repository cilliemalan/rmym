#!/usr/bin/env python3
"""Run the riscv-arch-test (ACT4) self-checking ELFs on mym.

Every *.elf under the ELF directory is run with `mym run <elf>`, for at most
`--timeout` seconds.
A test passes when mym exits with code 0 and the guest printed the
"RVCP-SUMMARY: TEST PASSED" line on its console. Failures are printed with
the tail of the guest's console output.

Tests listed in the exclusions file, or in the one for the host's architecture
(exclusions-aarch64.txt on an AArch64 host), are still run, but their failure does not
make this script fail. An excluded test that passes is reported, so that
stale exclusions get removed. Exclusions that match no ELF are reported too.

Exit status: 0 when every failure is excluded, 1 otherwise, 2 on a usage error.
"""

from __future__ import annotations

import argparse
import os
import platform
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent.parent
PASS_MARKER = "RVCP-SUMMARY: TEST PASSED"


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


def host_exclusions() -> Path | None:
    """The exclusions file for this host's architecture, if it has one."""
    if platform.machine().lower() in ("aarch64", "arm64"):
        return HERE / "exclusions-aarch64.txt"
    return None


def run_one(elf: Path, mym: Path, tier: str, seconds: int) -> Result:
    name = elf.name.removesuffix(".elf")
    try:
        completed = subprocess.run(
            [str(mym), "run", "--tier", tier, str(elf)],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=seconds,
            check=False,
        )
    except subprocess.TimeoutExpired as expired:
        # subprocess.run has killed mym by now.
        output = (expired.stdout or b"").decode("utf-8", errors="replace")
        return Result(elf, name, False, f"no result within {seconds} s", output)
    output = completed.stdout.decode("utf-8", errors="replace")
    code = completed.returncode
    marker = PASS_MARKER in output
    if code == 0 and marker:
        status = "passed"
    elif code == 0:
        status = "exit code 0 without the pass message"
    elif code < 0 or code > 125:
        status = f"mym was killed (status {code})"
    elif code == 125:
        status = "mym failed (exit code 125)"
    else:
        status = f"guest exit code {code}"
    return Result(elf, name, code == 0 and marker, status, output)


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
    parser.add_argument(
        "--host-exclusions",
        type=Path,
        default=host_exclusions(),
        help="exclusions that hold only on this host's architecture (default: the file for this host, if any)",
    )
    parser.add_argument(
        "--tier",
        choices=("auto", "interpreter", "jit"),
        action="append",
        help="a tier policy to run under; may be repeated (default: every one this mym has, VER-SUITE-005)",
    )
    parser.add_argument("--timeout", type=int, default=60, help="seconds allowed per test (default: 60)")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1, help="tests run at once (default: all CPUs)")
    parser.add_argument("--output-lines", type=int, default=12, help="console lines shown per failure (default: 12)")
    arguments = parser.parse_args()

    if not arguments.mym.is_file() and arguments.mym.with_suffix(".exe").is_file():
        arguments.mym = arguments.mym.with_suffix(".exe")  # Windows
    if not arguments.mym.is_file():
        print(f"error: mym executable not found: {arguments.mym}", file=sys.stderr)
        return 2
    elfs = sorted(arguments.elf_dir.rglob("*.elf"))
    if not elfs:
        print(f"error: no *.elf files under {arguments.elf_dir}", file=sys.stderr)
        return 2
    exclusions = read_exclusions(arguments.exclusions)
    if arguments.host_exclusions is not None:
        for name, exclusion in read_exclusions(arguments.host_exclusions).items():
            if name in exclusions:
                print(f"error: {name} is excluded in both exclusions files", file=sys.stderr)
                return 2
            exclusions[name] = exclusion

    tiers = arguments.tier or available_tiers(arguments.mym, elfs[0], arguments.timeout)
    worst = 0
    for tier in tiers:
        worst = max(worst, run_tier(tier, elfs, exclusions, arguments))
    return worst


def available_tiers(mym: Path, elf: Path, seconds: int) -> list[str]:
    """The tier policies that differ from one another on this host: all three
    where mym has a JIT, and the interpreter alone where forcing the JIT is
    refused (INT-CFG-003)."""
    probe = subprocess.run(
        [str(mym), "run", "--tier", "jit", str(elf)],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        timeout=seconds,
        check=False,
    )
    if probe.returncode == 125 and b"unsupported" in probe.stderr:
        return ["interpreter"]
    return ["interpreter", "auto", "jit"]


def run_tier(tier: str, elfs: list[Path], exclusions: dict, arguments: argparse.Namespace) -> int:
    with ThreadPoolExecutor(max_workers=max(arguments.jobs, 1)) as pool:
        results = list(pool.map(lambda elf: run_one(elf, arguments.mym, tier, arguments.timeout), elfs))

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
        print(f"NOTE {result.name} is excluded but passes; remove it from its exclusions file")
    for name in unmatched:
        print(f"NOTE exclusion {name} matches no ELF")

    print(
        f"{len(results)} tests under {tier}: {len(passed)} passed, {len(failed)} failed "
        f"({len(excluded)} excluded, {len(unexpected)} unexpected)"
    )
    return 1 if unexpected else 0


if __name__ == "__main__":
    sys.exit(main())
