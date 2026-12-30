#!/usr/bin/env python3
"""Runs guest test programs on mym: the upstream ISA suite (pillar 2) and the
differential tests against Spike (pillar 3). See docs/spec/verification.md.

Every program in --guests is run with mymharness and must report a pass. It is
then compared, instruction by instruction, with a Spike commit log. The logs
are written to --logs by Spike if --spike is given, and otherwise must already
be there, which is how hosts without Spike check against identical reference
output (VER-CI-002).
"""

import argparse
import concurrent.futures
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent

# Spike configured as a mym machine (VER-DIFF-001): the same extensions and
# privilege modes, 16 PMP entries, no debug triggers, and RAM where mym has
# it. Zicclsm is what makes Spike allow misaligned accesses (BEH-ARCH-001).
# Keep in step with mym::platform::isa_string.
ISA = ("rv64imafdc_zicbom_zicbop_zicboz_zicclsm_zicfilp_zicntr_zicond_zicsr_zifencei_zihintntl"
       "_zihintpause_zihpm_zimop_zawrs_zfa_zfhmin_zca_zcb_zcd_zcmop_zba_zbb_zbc_zbkb_zbkc_zbkx_zbs"
       "_zknd_zkne_zknh_sstc_svade")
SPIKE_ARGS = [
    f"--isa={ISA}",
    "--priv=msu",
    "--pmpregions=16",
    "--triggers=0",
    "-m0x80000000:0x10000000",
    "--log-commits",
]
TIMEOUT = 120


def read_exclusions(path):
    """Returns {test: what} from an exclusions file."""
    excluded = {}
    for line in path.read_text().splitlines():
        fields = line.split()
        if not fields or fields[0].startswith("#"):
            continue
        if len(fields) < 4 or fields[1] not in ("run", "diff"):
            sys.exit(f"{path}: malformed line: {line}")
        excluded[fields[0]] = fields[1]
    return excluded


def read_ignored_csrs(path):
    numbers = []
    for line in path.read_text().splitlines():
        fields = line.split()
        if fields and not fields[0].startswith("#"):
            numbers.append(str(int(fields[0], 0)))
    return numbers


def check(args, guest, what_excluded, ignored_csrs):
    """Runs one test. Returns (name, problem), where problem is None on success."""
    name = guest.name
    try:
        ran = subprocess.run([args.harness, "run", str(guest)], capture_output=True, text=True,
                             timeout=TIMEOUT)
        if ran.returncode != 0:
            return name, "run: " + ran.stderr.strip()
        if what_excluded == "diff" or args.no_diff:
            return name, None

        log = args.logs / (name + ".log")
        if args.spike:
            made = subprocess.run([args.spike, *SPIKE_ARGS, f"--log={log}", str(guest)],
                                  capture_output=True, text=True, timeout=TIMEOUT)
            if made.returncode != 0:
                return name, "spike: " + made.stderr.strip()
        elif not log.exists():
            return name, f"no reference log {log}"

        command = [args.harness, "diff", str(guest), str(log)]
        if args.strict_fp:
            command.append("--strict-fp")
        for number in ignored_csrs:
            command += ["--ignore-csr", number]
        compared = subprocess.run(command, capture_output=True, text=True, timeout=TIMEOUT)
        if compared.returncode != 0:
            return name, "diff: " + compared.stderr.strip()
        return name, None
    except subprocess.TimeoutExpired as expired:
        return name, f"timed out: {expired.cmd[0]}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--harness", required=True, help="path to mymharness")
    parser.add_argument("--guests", required=True, type=pathlib.Path,
                        help="directory of guest test programs")
    parser.add_argument("--logs", type=pathlib.Path,
                        help="directory of Spike commit logs, read or written")
    parser.add_argument("--spike", help="path to Spike; writes the logs")
    parser.add_argument("--no-diff", action="store_true", help="skip the differential tests")
    parser.add_argument("--strict-fp", action="store_true",
                        help="also compare the best-effort parts of floating point (BEH-FP-005);"
                             " for investigation, not a gate (VER-FP-001)")
    parser.add_argument("--exclusions", type=pathlib.Path, default=HERE / "exclusions.txt")
    parser.add_argument("--ignored-csrs", type=pathlib.Path, default=HERE / "ignored_csrs.txt")
    args = parser.parse_args()
    if not args.no_diff and not args.logs:
        parser.error("--logs is needed unless --no-diff is given")
    if args.logs:
        args.logs.mkdir(parents=True, exist_ok=True)

    excluded = read_exclusions(args.exclusions)
    ignored_csrs = read_ignored_csrs(args.ignored_csrs)
    guests = sorted(path for path in args.guests.iterdir() if path.is_file())
    if not guests:
        sys.exit(f"no guest programs in {args.guests}")
    unknown = set(excluded) - {guest.name for guest in guests}
    if unknown:
        sys.exit(f"excluded tests that do not exist: {', '.join(sorted(unknown))}")

    selected = [guest for guest in guests if excluded.get(guest.name) != "run"]
    with concurrent.futures.ThreadPoolExecutor() as pool:
        results = list(pool.map(
            lambda guest: check(args, guest, excluded.get(guest.name), ignored_csrs), selected))

    failures = [(name, problem) for name, problem in results if problem]
    for name, problem in failures:
        print(f"FAIL {name}: {problem}")
    not_compared = sum(1 for guest in selected if excluded.get(guest.name) == "diff")
    compared = 0 if args.no_diff else len(selected) - not_compared
    print(f"{len(selected) - len(failures)} of {len(selected)} passed "
          f"({compared} compared with Spike, {len(guests) - len(selected)} excluded)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
