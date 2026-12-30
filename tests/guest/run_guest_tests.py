#!/usr/bin/env python3
"""Runs guest test programs on mym: the upstream ISA suite (pillar 2), the
differential tests against Spike (pillar 3), and the comparison of state
digests between tier policies and hosts (pillar 4 and VER-DET-001). See
docs/spec/verification.md.

Every program in --guests is run with mymharness under each tier policy the
build has, and must report a pass (VER-SUITE-005). It is then compared,
instruction by instruction, with a Spike commit log. The logs are written to
--logs by Spike if --spike is given, and otherwise must already be there,
which is how hosts without Spike check against identical reference output
(VER-CI-002).

With --digests, each program is also run in slices of awkward lengths and the
digest of its state at every slice boundary taken. Every tier policy must give
the same digest (VER-TIER-001, VER-TIER-002), and it must be the one in the
file, which --write-digests writes instead: a file written on one host and
checked on the others is the comparison between hosts (VER-DET-001). Programs
that compute in floating point are compared only with a file written on a
host of the same architecture (VER-DET-002). Each program is then run once
more with the machine replaced every few slices by one restored from a
snapshot of it, which must give the same digest again (INT-SNAP-003,
VER-DET-003).
"""

import argparse
import concurrent.futures
import pathlib
import platform
import re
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
# How many slices pass between one snapshot and the next, where a run is to
# be snapshotted and restored on its way.
SNAPSHOT_EVERY = 5
# The programs whose results depend on the best-effort parts of floating point
# (BEH-FP-005): the suites of F, D, Zfa and Zfhmin, and mym's own for them.
FLOATING_POINT = re.compile(r"rv64u(f|d|zfa|zfh)-|mym-p-(fcvt_edges|zfa_zfhmin)$")
ARCHITECTURES = {"amd64": "x86_64", "arm64": "aarch64"}


def host_architecture():
    machine = platform.machine().lower()
    return ARCHITECTURES.get(machine, machine)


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


def read_digests(path):
    """Returns (architecture, {test: digest}) from a digests file."""
    architecture = None
    digests = {}
    for line in path.read_text().splitlines():
        fields = line.split()
        if len(fields) == 2 and fields[0] == "architecture":
            architecture = fields[1]
        elif len(fields) == 2:
            digests[fields[0]] = fields[1]
    return architecture, digests


def tier_options(tier):
    """The options that select a tier policy. Under `auto` a region is compiled
    as soon as execution arrives at it (VER-TIER-002): the programs here are
    short, and would otherwise be over before anything was compiled."""
    return ["--tier", tier] + (["--jit-threshold", "1"] if tier == "auto" else [])


def take_digest(args, guest, tier, snapshots=False):
    """Returns (digest, problem) of one program under one tier policy; with
    `snapshots`, of a run in which the machine is replaced, every few slices,
    by one made from a snapshot of it."""
    command = [args.harness, "digest", str(guest), *tier_options(tier)]
    what = f"digest under {tier}"
    if snapshots:
        command += ["--snapshot-every", str(SNAPSHOT_EVERY)]
        what += " with snapshots"
    ran = subprocess.run(command, capture_output=True, text=True, timeout=TIMEOUT)
    found = re.search(r"digest=([0-9a-f]{16})", ran.stdout)
    if ran.returncode != 0 or not found:
        return None, f"{what}: " + (ran.stderr.strip() or ran.stdout.strip())
    return found[1], None


def check(args, guest, what_excluded, ignored_csrs):
    """Runs one test. Returns (name, problem, digest), where problem is None on
    success and digest is None unless digests were asked for."""
    name = guest.name
    try:
        for tier in args.tier:
            ran = subprocess.run([args.harness, "run", str(guest), *tier_options(tier)],
                                 capture_output=True, text=True, timeout=TIMEOUT)
            if ran.returncode != 0:
                return name, f"run under {tier}: " + ran.stderr.strip(), None

        digest = None
        if args.digests:
            for tier in args.tier:
                taken, problem = take_digest(args, guest, tier)
                if problem:
                    return name, problem, None
                if digest is not None and taken != digest:
                    return name, f"digest under {tier} is {taken}, under {args.tier[0]} {digest}", None
                digest = taken
            # INT-SNAP-003, VER-DET-003: and the same again where the machine
            # is snapshotted and restored on the way, under the last policy,
            # which is the one that has most beside the machine's state.
            taken, problem = take_digest(args, guest, args.tier[-1], snapshots=True)
            if problem:
                return name, problem, None
            if taken != digest:
                return name, f"digest with snapshots is {taken}, without {digest}", None

        if what_excluded == "diff" or args.no_diff:
            return name, None, digest

        log = args.logs / (name + ".log")
        if args.spike:
            made = subprocess.run([args.spike, *SPIKE_ARGS, f"--log={log}", str(guest)],
                                  capture_output=True, text=True, timeout=TIMEOUT)
            if made.returncode != 0:
                return name, "spike: " + made.stderr.strip(), None
        elif not log.exists():
            return name, f"no reference log {log}", None

        command = [args.harness, "diff", str(guest), str(log)]
        if args.strict_fp:
            command.append("--strict-fp")
        for number in ignored_csrs:
            command += ["--ignore-csr", number]
        compared = subprocess.run(command, capture_output=True, text=True, timeout=TIMEOUT)
        if compared.returncode != 0:
            return name, "diff: " + compared.stderr.strip(), None
        return name, None, digest
    except subprocess.TimeoutExpired as expired:
        return name, f"timed out: {' '.join(expired.cmd[:2])}", None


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
    parser.add_argument("--tier", action="append",
                        help="a tier policy to run under: auto, interpreter or jit; may be"
                             " repeated (default: every one the build has)")
    parser.add_argument("--digests", type=pathlib.Path,
                        help="file of state digests to compare with, or to write")
    parser.add_argument("--write-digests", action="store_true",
                        help="write --digests instead of comparing with it")
    parser.add_argument("--exclusions", type=pathlib.Path, default=HERE / "exclusions.txt")
    parser.add_argument("--ignored-csrs", type=pathlib.Path, default=HERE / "ignored_csrs.txt")
    args = parser.parse_args()
    if not args.no_diff and not args.logs:
        parser.error("--logs is needed unless --no-diff is given")
    if args.logs:
        args.logs.mkdir(parents=True, exist_ok=True)
    if not args.tier:
        listed = subprocess.run([args.harness, "tiers"], capture_output=True, text=True)
        if listed.returncode != 0:
            sys.exit(f"{args.harness} tiers: {listed.stderr.strip()}")
        args.tier = listed.stdout.split()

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

    failures = [(name, problem) for name, problem, _ in results if problem]
    digests_compared = 0
    if args.digests:
        taken = {name: digest for name, _, digest in results if digest}
        if args.write_digests:
            lines = [f"architecture {host_architecture()}"]
            lines += [f"{name} {digest}" for name, digest in sorted(taken.items())]
            args.digests.write_text("\n".join(lines) + "\n")
        elif not args.digests.exists():
            print(f"note: no {args.digests}: the tier policies were compared with each other only")
        else:
            architecture, expected = read_digests(args.digests)
            same_architecture = architecture == host_architecture()
            for name, digest in sorted(taken.items()):
                if FLOATING_POINT.search(name) and not same_architecture:
                    continue
                digests_compared += 1
                if name not in expected:
                    failures.append((name, f"no digest in {args.digests}"))
                elif expected[name] != digest:
                    failures.append((name, f"digest is {digest}, and {expected[name]} on the"
                                           f" host that wrote {args.digests.name}"))
    for name, problem in failures:
        print(f"FAIL {name}: {problem}")
    not_compared = sum(1 for guest in selected if excluded.get(guest.name) == "diff")
    compared = 0 if args.no_diff else len(selected) - not_compared
    failed = len({name for name, _ in failures})
    digest_note = f", {digests_compared} digests compared" if digests_compared else ""
    print(f"{len(selected) - failed} of {len(selected)} passed under {', '.join(args.tier)} "
          f"({compared} compared with Spike{digest_note}, {len(guests) - len(selected)} excluded)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
