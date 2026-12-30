# riscv-arch-test on mym

The RISC-V Architectural Certification Tests
([riscv-arch-test](https://github.com/riscv/riscv-arch-test), ACT4 framework)
are run unmodified (VER-SUITE-002). The framework selects the tests that apply
to the machine described in `mym-rv64/`, runs them on the Sail reference model
to get the expected results, and builds self-checking ELFs. `run_arch_tests.py`
runs those ELFs on mym.

| Pinned | Version |
|---|---|
| riscv-arch-test | commit `5cea4c08876c1844c827a878987c8d2f8b8cd305` (`riscv-arch-test.pin`) |
| Sail RISC-V model (`sail_riscv_sim`) | 0.17.1 (`sail.pin`) |
| Compiler | LLVM/Clang 22 with the RISC-V backend and `ld.lld` |

Also needed, to generate the tests: Python 3.11 or later, `make` and `git`.
Running them needs only Python.

CI does all of this (`.github/workflows/ci.yml`): one job generates the ELFs on
Linux, and every host runs them. The ELFs depend only on the two pins and on
`mym-rv64/`, so CI keeps them and generates them again only when one of those
changes.

## Files

- `mym-rv64/test_config.yaml`: the framework configuration. It names the tools
  (`clang`, `llvm-objdump`, `sail_riscv_sim`), which are looked up on `PATH`.
- `mym-rv64/mym-rv64.yaml`: the UDB description of mym: extensions and
  parameters. The framework selects tests from it.
- `mym-rv64/sail.json`: the Sail model configuration. It must describe the same
  machine as the UDB file; the framework does not generate it yet. It started
  as `config/spike/spike-rv64-m/sail.json` from riscv-arch-test, with the
  comments removed.
- `mym-rv64/rvmodel_macros.h`: how a test powers off with a pass or fail code,
  prints to the UART, reaches the CLINT, and raises and clears the machine and
  supervisor external interrupts.
- `mym-rv64/link.ld`: the memory layout of a test: 256 MiB of RAM at
  `0x8000_0000`, less the top 4 KiB that holds the device tree.
- `exclusions.txt`: tests that are allowed to fail, with the requirement that
  justifies each. `exclusions-aarch64.txt` adds those that fail only on an
  AArch64 host, which `run_arch_tests.py` reads when it runs on one.
- `run_arch_tests.py`: runs the ELFs on mym.
- `COPYING.BSD`: the BSD 3-Clause licence of riscv-arch-test, copied from it.
  `rvmodel_macros.h`, `link.ld` and `sail.json` in `mym-rv64/` are derived from
  riscv-arch-test and remain under that licence, not mym's MIT licence.

## Install the prerequisites

Nothing here needs root. `$ACT` is any scratch directory outside the
repository, and `$MYM_REPO` is this repository.

```sh
export ACT=/path/to/scratch
export MYM_REPO=/path/to/mym
mkdir -p "$ACT/sail"

# riscv-arch-test at the pinned commit
git clone https://github.com/riscv/riscv-arch-test "$ACT/riscv-arch-test"
git -C "$ACT/riscv-arch-test" checkout 5cea4c08876c1844c827a878987c8d2f8b8cd305

# the framework and test generators, in a Python virtual environment
python3 -m venv "$ACT/venv"
"$ACT/venv/bin/pip" install \
    -e "$ACT/riscv-arch-test/framework" \
    -e "$ACT/riscv-arch-test/generators/testgen" \
    -e "$ACT/riscv-arch-test/generators/coverage"

# Sail model 0.17.1
curl --location \
    "https://github.com/riscv/sail-riscv/releases/download/0.17.1/sail-riscv-$(uname)-$(arch).tar.gz" \
    | tar xz --directory="$ACT/sail" --strip-components=1
```

Clang 22 and `ld.lld` come from the system. The LLVM packages for Debian and
Ubuntu install them in `/usr/lib/llvm-22/bin`.

## Generate the ELFs

```sh
source "$ACT/venv/bin/activate"
export PATH="/usr/lib/llvm-22/bin:$ACT/sail/bin:$PATH"
cd "$ACT/riscv-arch-test"
make UV= MISE= WORKDIR="$ACT/work" \
    CONFIG_FILES="$MYM_REPO/tests/guest/act/mym-rv64/test_config.yaml"
```

`UV=` and `MISE=` make the Makefile use the activated virtual environment even
when `uv` or `mise` is installed. To use other tools, put them first on `PATH`
under the names in `test_config.yaml`, or edit the three `*_exe` lines there
(they accept absolute paths).

The first run generates the test sources into `tests/` of the riscv-arch-test
clone (about 3 minutes on 22 cores), then builds the ELFs (about 4 minutes).
The ELFs are in `$ACT/work/mym-rv64/elfs`, and the list of selected suites is
`$ACT/work/mym-rv64/test_list.md`.

Useful `make` variables: `EXTENSIONS=F,Zba` or `EXTENSIONS=Sm_mcsr_walk` builds
only those suites or test groups; `DEBUG=True` also writes a disassembly next to
each ELF and a Sail trace next to each signature.

## Run them on mym

```sh
cmake --build --preset release      # from $MYM_REPO, if mym is not built
python3 "$MYM_REPO/tests/guest/act/run_arch_tests.py" "$ACT/work/mym-rv64/elfs"
```

Each ELF is run as `mym run <elf>` for at most 60 seconds, all CPUs at once. A test passes
when mym exits with code 0 and the guest printed `RVCP-SUMMARY: TEST PASSED`.
The script prints each failure with the guest's diagnostic output and then the
counts. It exits with 1 if a test fails that is not listed in `exclusions.txt`.
`--mym` (or `$MYM`) selects another mym executable; `--help` lists the rest.

A failing test prints the test case, the instruction, the register, and the
bad and expected values, and stops at that first failed check.

## What the configuration selects

For milestone 2 the framework selects 845 tests, in 58 suites:

- unprivileged: I, M, Zmmul, Zaamo, Zalrsc, F, D, Zfa, Zfhmin, Zca, Zcb, Zcd,
  Zcmop, Zba, Zbb, Zbc, Zbs, Zbkb, Zbkc, Zbkx, Zknd, Zkne, Zknh, Zicond,
  Zicbom, Zicbop, Zicboz, Zimop, Zihintntl, Zihintpause, Zicsr, Zicntr, Zihpm,
  Zifencei and Zicclsm;
- privileged: Sm, S, U, Exceptions, Interrupts, PMP, Sv, Svade, Svbare, Sstc,
  Sstvala, Sstvecd, Ssccptr, Sscounterenw, Ssu64xl, Zawrs, Za64rs, Zic64b,
  Ziccamoa, Ziccif, Ziccrse, ZicsrF and Zicfilp.

`test_list.md` in the work directory has the number of tests in each.

Not selected, because `mym-rv64.yaml` does not declare them: every test that
needs the hypervisor or vector extensions, Sv48 or Sv57, Svadu, Svinval,
Svnapot, Svpbmt, Smepmp, Smstateen, Sscofpmf, debug triggers (Sdtrig), Zfh
beyond Zfhmin, Zacas, Zabha, Zkr, Zicfiss, and every other extension mym does
not implement. When mym gains one of these, declare it in both `mym-rv64.yaml`
and `sail.json`. Within the selected suites, the tests that wait for a WFI to
time out are left out (`WFI_FINITE: false`): on mym a WFI waits until an
interrupt is pending.

These points of the configuration are worth knowing:

- Some extensions are declared because UDB requires them: Zbkc of any machine
  with Zbc (it is the `clmul` and `clmulh` subset), and Za128rs of any machine
  with Za64rs.
- Ssccptr, Sscounterenw, Sstvala, Sstvecd, Ssu64xl, Za64rs, Zic64b, Ziccamoa,
  Ziccif and Ziccrse name properties of a machine, not instructions or CSRs.
  mym has each property, so they are declared and their tests run, although
  mym does not list them in the ISA string of its device tree.
- The external interrupts come from the UART through the PLIC. `RVMODEL_BOOT`
  enables the UART's transmitter-empty interrupt, which stays raised, and
  gives its PLIC source a priority. A test then raises or clears the machine
  or supervisor external interrupt by enabling or disabling that source for
  the PLIC's M-mode or S-mode context. Below M-mode the write goes through the
  tests' M-mode handler, since the test may have translation on. The Sail
  reference runs its own build of each test, which uses Sail's interrupt
  generator instead.
- `NUM_PMP_ENTRIES` is 64 and `NUM_USABLE_PMP_ENTRIES` is 16 (`pmp.count` and
  `pmp.usable_count` in `sail.json`): the CSRs of all 64 entries exist, and
  those of entries 16 to 63 are read-only zero.
- `ZAWRS_NTO_IS_NOP` is false (`Zawrs.nto.is_nop` in `sail.json`). `wrs.nto`
  returns at once on mym, but below M-mode with `mstatus.TW` set it is an
  illegal instruction, at once, as a wait with a time limit of zero. Sail
  modelled as a NOP would never raise that exception. Modelled as a wait, it
  raises it after its time limit, and the tests do not depend on how long
  that takes. `wrs.sto` never traps on mym, which is Sail's NOP.
- `platform.reservation` in `sail.json` says that a store-conditional succeeds
  only with the address and size of the load-reserved, and that neither `mret`
  nor a store by the same hart ends a reservation. mym compares the value
  instead of tracking stores (ADR-0004), which no test here tells apart.
