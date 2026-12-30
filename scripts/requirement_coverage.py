#!/usr/bin/env python3
"""Lists the requirements that no test cites (VER-TRACE-002).

Requirements are the identifiers defined in docs/spec. The traceability table
in docs/spec/verification.md assigns them to verification pillars; a
requirement is a gap if no test of a pillar it is assigned to cites it
(VER-TRACE-001). A row of the table may instead mark requirements for review,
or say that they are due "from milestone N": those are not gaps until
docs/spec/implementation.md says that milestone is implemented
(VER-TRACE-004). A later row overrides an earlier one.

    requirement_coverage.py            list the gaps
    requirement_coverage.py --all      also list what covers each requirement,
                                       and what is not due yet
    requirement_coverage.py --check    exit with status 1 if there is a gap, a
                                       requirement in no row, or a citation
                                       of a requirement that does not exist

Pillars are told apart by where a test lives:
    1  tests/*.cpp, tests/*.c          unit tests in mymtest
    2  tests/guest/                    upstream ISA suites
    3  tests/guest/, tests/tools/      differential tests
    4  tests/fuzz/,                    fuzzing, and the comparison of state
       tests/guest/run_guest_tests.py, digests between tier policies
       tests/tools/mymharness.cpp
    5  tests/cli_test.py,              system tests: the command line, the
       tests/serve_test.py,            machine process, the test kernel and
       tests/guest/kernel/,            the Linux boot, and the container test
       tests/guest/linux/,
       tests/guest/container/
"""

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SPEC = ROOT / "docs" / "spec"
IDENTIFIER = re.compile(r"\b((?:BEH|INT|IMP|VER)-[A-Z]+)-(\d{3})\b")
DEFINITION = re.compile(r"^- \*\*((?:BEH|INT|IMP|VER)-[A-Z]+-\d{3})\*\*", re.MULTILINE)


def defined_requirements():
    found = []
    for path in sorted(SPEC.glob("*.md")):
        found += DEFINITION.findall(path.read_text())
    return found


def pillars_of(path):
    relative = path.relative_to(ROOT).as_posix()
    if relative in ("tests/cli_test.py", "tests/serve_test.py") or \
            relative.startswith(("tests/guest/kernel/", "tests/guest/linux/",
                                 "tests/guest/container/")):
        return {5}
    if relative in ("tests/guest/run_guest_tests.py", "tests/tools/mymharness.cpp"):
        return {2, 3, 4}
    if relative.startswith("tests/fuzz/"):
        return {4}
    if relative.startswith("tests/guest/") or relative.startswith("tests/tools/"):
        return {2, 3}
    if relative.startswith("tests/") and path.suffix in (".cpp", ".c", ".hpp"):
        return {1}
    return set()


def citations():
    """Returns {requirement: {pillar: [files]}} for every citation in tests/."""
    cited = {}
    for path in sorted((ROOT / "tests").rglob("*")):
        if not path.is_file() or not pillars_of(path):
            continue
        try:
            text = path.read_text()
        except UnicodeDecodeError:
            continue
        for group, number in set(IDENTIFIER.findall(text)):
            for pillar in pillars_of(path):
                cited.setdefault(f"{group}-{number}", {}).setdefault(pillar, []).append(
                    path.relative_to(ROOT).as_posix())
    return cited


def expand(cell, defined):
    """The requirements a cell of the traceability table names: groups such as
    `BEH-ISA`, lists such as `BEH-DET-002, 003`, ranges such as
    `BEH-FP-001 to 004`."""
    named = []
    group = None
    for part in re.split(r",\s*", cell):
        part = part.strip()
        span = re.fullmatch(r"(?:([A-Z]+-[A-Z]+)-)?(\d{3}) to (\d{3})", part)
        single = re.fullmatch(r"(?:([A-Z]+-[A-Z]+)-)?(\d{3})", part)
        if span:
            group = span.group(1) or group
            named += [f"{group}-{number:03d}"
                      for number in range(int(span.group(2)), int(span.group(3)) + 1)]
        elif single:
            group = single.group(1) or group
            named.append(f"{group}-{single.group(2)}")
        elif re.fullmatch(r"[A-Z]+-[A-Z]+", part):
            named += [name for name in defined if name.rsplit("-", 1)[0] == part]
        else:
            sys.exit(f"cannot read traceability cell: {cell!r}")
    return [name for name in named if name in defined]


def assignments(defined):
    """Returns {requirement: (set of pillars, milestone it is due from)}. The
    set is empty for review-only and best-effort requirements; the milestone
    is 0 where the table names none."""
    text = (SPEC / "verification.md").read_text()
    table = text[text.index("| Requirements | Pillars |"):]
    assigned = {}
    for line in table.splitlines()[2:]:
        if not line.startswith("|"):
            break
        cells = [cell.strip() for cell in line.strip("|").split("|")]
        due = re.search(r"from milestone (\d)", cells[1])
        pillars_text = cells[1][:due.start()] if due else cells[1]
        pillars = {int(number) for number in re.findall(r"\b[1-5]\b", pillars_text)}
        for name in expand(cells[0], defined):
            assigned[name] = (pillars, int(due[1]) if due else 0)
    return assigned


def implemented_milestone():
    """The latest milestone docs/spec/implementation.md says is implemented."""
    text = (SPEC / "implementation.md").read_text()
    status = re.search(r"^Status: milestones? ([\d, and]+) (?:is|are) implemented", text,
                       re.MULTILINE)
    if not status:
        sys.exit("implementation.md does not say which milestones are implemented")
    return max(int(number) for number in re.findall(r"\d", status[1]))


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--all", action="store_true",
                        help="also list what is covered and what is not due yet")
    parser.add_argument("--check", action="store_true", help="fail if anything is amiss")
    args = parser.parse_args()

    defined = defined_requirements()
    assigned = assignments(defined)
    cited = citations()
    implemented = implemented_milestone()

    # The verification requirements describe the tests themselves.
    unassigned = [name for name in defined
                  if name not in assigned and not name.startswith("VER-")]
    unknown = sorted(name for name in cited if name not in defined)
    gaps = []
    not_due = 0
    for name in defined:
        pillars, milestone = assigned.get(name, (set(), 0))
        if not pillars:
            continue  # review only, or best effort
        covering = {pillar: files for pillar, files in cited.get(name, {}).items()
                    if pillar in pillars}
        if args.all and covering:
            files = sorted({file for files in covering.values() for file in files})
            print(f"covered  {name}  {', '.join(files)}")
        if covering:
            continue
        if milestone > implemented:
            not_due += 1
            if args.all:
                print(f"not due  {name}  from milestone {milestone}")
            continue
        elsewhere = sorted({file for files in cited.get(name, {}).values() for file in files})
        gaps.append((name, sorted(pillars), elsewhere))

    for name, pillars, elsewhere in gaps:
        note = f"  (cited only in {', '.join(elsewhere)})" if elsewhere else ""
        print(f"gap      {name}  pillars {', '.join(map(str, pillars))}{note}")
    for name in unassigned:
        print(f"unassigned  {name}  is in no row of the traceability table")
    for name in unknown:
        print(f"unknown  {name}  is cited by a test but not defined")
    print(f"{len(defined)} requirements, {len(gaps)} gaps, {not_due} not due until a later "
          f"milestone, {len(unassigned)} unassigned, {len(unknown)} unknown citations")

    if args.check and (gaps or unassigned or unknown):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
