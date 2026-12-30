// mymharness: runs guest test programs on a mym machine, for the upstream ISA
// suites (pillar 2), the differential tests against Spike (pillar 3) and the
// benchmarks. See docs/spec/verification.md.
//
//   mymharness run <elf> [--max-instructions <n>]
//       Runs a riscv-tests style program until it writes its result to the
//       `tohost` symbol. Exits 0 if the program reported a pass. A program
//       with no such symbol, as the test kernel is (VER-SYS-001), is run
//       until it powers off, and passes if its exit code is 0.
//
//   mymharness diff <elf> <spike-commit-log> [--strict-fp] [--ignore-csr <number>]...
//       Steps the program one instruction at a time, with mym's trace on,
//       alongside a log written by `spike --log-commits`. For every retired
//       instruction it checks the trace record's address, instruction bits
//       and privilege mode against Spike's, every register, CSR and memory
//       change Spike logged against the machine, and that the trace reports
//       no change Spike did not log (VER-DIFF-002, INT-DBG-004, IMP-TRACE-001). The value of an
//       ignored CSR is not compared, and what the guest reads from one is
//       replaced with what Spike read, so that the two stay in step
//       (VER-DIFF-004). The best-effort parts of floating point (BEH-FP-005)
//       are treated the same way: after an arithmetic instruction the flags,
//       a result rounded other than to nearest-even, and which NaN a result
//       is, are taken from Spike rather than compared (VER-DIFF-003), unless
//       --strict-fp is given.
//
//   mymharness bench <elf> [--raw <address>=<file>]... [--ticks <n>]
//       Runs a guest and reports how many instructions it retired and how
//       long the host took over them (VER-PERF-001), as
//       `retired=<count> seconds=<host seconds>`. The guest runs until it
//       powers off, which it must do with exit code 0, or, with --ticks, for
//       that much guest time. Only the time spent inside the machine is
//       counted, and it is the harness that reads the host's clock: nothing
//       the guest can see depends on it.
//
//   mymharness digest <elf> [--raw <address>=<file>]... [--seed <n>]
//                     [--per-tick <n>] [--max-instructions <n>] [--ticks <n>]
//                     [--memory-every <n>] [--trail] [--kernel-boot]
//                     [--snapshot-every <n>]
//       Runs a guest in slices of varied and awkward lengths, some of them
//       single steps, and prints a digest of the machine's state at every
//       slice boundary and of everything it printed, as
//       `digest=<hex> slices=<count> retired=<count>`. The lengths come from
//       the seed, so a run repeats exactly. Two runs of one guest with one
//       seed must print the same digest on any host and under any tier
//       policy (VER-TIER-001, VER-TIER-002, VER-DET-001). The guest runs
//       until it reports a result as for `run`, which must be a pass, or with
//       --ticks for that much guest time. RAM is part of the last boundary's
//       digest, and of every <n>th with
//       --memory-every. --trail also prints each boundary, which is how the
//       first one that differs between two runs is found. With --kernel-boot
//       the file is a kernel, booted with no firmware (BEH-BOOT-007), and
//       --ticks is needed, since such a guest has no other way to end. With
//       --snapshot-every, the machine is replaced at every <n>th boundary by
//       one made from a snapshot of it, which must change no digest
//       (INT-SNAP-003, VER-DET-003).
//
//   mymharness snapshot <elf> <file> [--ticks <n>]
//       Runs a guest for <n> ticks (default 10) and writes a snapshot of the
//       machine to the file: a seed for the fuzzing of the snapshot reader
//       (VER-FUZZ-001).
//
//   mymharness random [--seeds <n>] [--first <n>] [--words <n>] [--ticks <n>]
//       Makes <n> random programs (default 200), of valid and invalid
//       instructions, with stores into their own code and jumps into the
//       middle of instructions, one for each seed from --first on, and runs
//       each under every tier policy the build has in slices of awkward
//       lengths. The state digest at every slice boundary must be the same
//       under each as under the interpreter (VER-TIER-003). A seed that
//       fails is named, and repeats.
//
//   mymharness tiers
//       Prints the tier policies this build can run that differ from one
//       another, one to a line, for a caller that runs a suite under each
//       (VER-SUITE-005).
//
// Every command that runs a guest takes --tier <auto|interpreter|jit>
// (default auto), and --jit-threshold <n>: how often execution arrives at an
// address before the region there is compiled under `auto`, which the tier
// comparison sets low (VER-TIER-002).
//
// It links the core directly, as tests may.
#include "core/digest.hpp"
#include "core/error.hpp"
#include "core/fp.hpp"
#include "core/jit/jit.hpp"
#include "core/machine.hpp"

#include "../random_program.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using mym::u32;
using mym::u64;
using mym::u8;

constexpr int exit_pass = 0;
constexpr int exit_fail = 1;
constexpr int exit_usage = 2;

std::optional<std::vector<u8>> read_file(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    const std::vector<char> bytes((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
    return std::vector<u8>(bytes.begin(), bytes.end());
}

template <typename T>
T field(const std::vector<u8>& bytes, std::size_t offset) {
    if (offset > bytes.size() || sizeof(T) > bytes.size() - offset) {
        throw mym::Error(mym::ErrorCode::invalid_image, "ELF section data lies outside the file");
    }
    return mym::load_le<T>(bytes.data() + offset);
}

/// The value of a symbol in a 64-bit ELF file's symbol table.
std::optional<u64> find_symbol(const std::vector<u8>& elf, std::string_view name) {
    const u64 section_table = field<u64>(elf, 40);
    const std::size_t section_count = field<mym::u16>(elf, 60);
    constexpr std::size_t section_size = 64;
    constexpr u32 type_symbol_table = 2;
    constexpr std::size_t symbol_size = 24;

    for (std::size_t index = 0; index < section_count; ++index) {
        const auto header = static_cast<std::size_t>(section_table) + index * section_size;
        if (field<u32>(elf, header + 4) != type_symbol_table) {
            continue;
        }
        const auto symbols = static_cast<std::size_t>(field<u64>(elf, header + 24));
        const auto symbols_size = static_cast<std::size_t>(field<u64>(elf, header + 32));
        const std::size_t strings_section = field<u32>(elf, header + 40);
        const auto strings_header =
            static_cast<std::size_t>(section_table) + strings_section * section_size;
        const auto strings = static_cast<std::size_t>(field<u64>(elf, strings_header + 24));

        for (std::size_t at = symbols; at + symbol_size <= symbols + symbols_size;
             at += symbol_size) {
            std::size_t name_at = strings + field<u32>(elf, at);
            std::string symbol;
            for (char c = 0; (c = static_cast<char>(field<u8>(elf, name_at))) != '\0'; ++name_at) {
                symbol.push_back(c);
            }
            if (symbol == name) {
                return field<u64>(elf, at + 8);
            }
        }
    }
    return std::nullopt;
}

u64 read_u64(mym::Machine& machine, u64 address) {
    std::array<u8, 8> bytes{};
    machine.read_memory(address, bytes);
    return mym::load_le<u64>(bytes.data());
}

// --- run ----------------------------------------------------------------------

int run(const mym::MachineConfig& config, const std::string& path, u64 max_instructions) {
    const auto elf = read_file(path);
    if (!elf) {
        std::fprintf(stderr, "cannot read %s\n", path.c_str());
        return exit_usage;
    }
    const auto tohost = find_symbol(*elf, "tohost");

    mym::Machine machine(config);
    machine.load_elf(*elf);
    const u64 per_tick = machine.config().instructions_per_tick;
    constexpr u64 slice_ticks = 1000;
    for (u64 executed = 0; executed < max_instructions; executed += slice_ticks * per_tick) {
        const mym::RunResult result = machine.run(slice_ticks);
        if (!tohost) {
            if (result.reason == mym::StopReason::power_off) {
                if (result.exit_code == 0) {
                    return exit_pass;
                }
                // What the guest printed says which of its checks failed.
                std::string console(4096, '\0');
                console.resize(
                    machine.uart_read(reinterpret_cast<u8*>(console.data()), console.size()));
                std::fprintf(stderr, "%s: exit code %u\n%s", path.c_str(), result.exit_code,
                             console.c_str());
                return exit_fail;
            }
            continue;
        }
        if (result.reason != mym::StopReason::budget_exhausted &&
            result.reason != mym::StopReason::idle) {
            std::fprintf(stderr, "%s: unexpected stop reason %u\n", path.c_str(),
                         static_cast<unsigned>(result.reason));
            return exit_fail;
        }
        const u64 value = read_u64(machine, *tohost);
        if (value == 1) {
            return exit_pass;
        }
        if (value != 0) {
            std::fprintf(stderr, "%s: failed test %" PRIu64 "\n", path.c_str(), value >> 1);
            return exit_fail;
        }
    }
    std::fprintf(stderr, "%s: no result after %" PRIu64 " instructions\n", path.c_str(),
                 max_instructions);
    return exit_fail;
}

// --- diff ---------------------------------------------------------------------

struct Change {
    u32 number = 0;
    u64 value = 0;
};

struct MemoryWrite {
    u64 address = 0;
    u64 value = 0;
    unsigned size = 0;
};

/// One line of a Spike commit log: an instruction that retired.
struct Commit {
    u32 privilege = 0;
    u64 pc = 0;
    u32 instruction = 0;
    std::vector<Change> x;
    std::vector<Change> f;
    std::vector<Change> csr;
    std::vector<MemoryWrite> stores;
};

bool starts_with_digit(std::string_view text) {
    return !text.empty() && text[0] >= '0' && text[0] <= '9';
}

/// Parses a commit line. Returns nullopt for a line that is not one.
std::optional<Commit> parse_commit(const std::string& line) {
    std::istringstream in(line);
    std::string core;
    std::string hart;
    std::string pc;
    std::string instruction;
    Commit commit;
    if (!(in >> core >> hart >> commit.privilege >> pc >> instruction) || core != "core" ||
        instruction.size() < 4 || instruction.front() != '(') {
        return std::nullopt;
    }
    commit.pc = std::strtoull(pc.c_str(), nullptr, 16);
    commit.instruction = static_cast<u32>(std::strtoull(instruction.c_str() + 1, nullptr, 16));

    std::vector<std::string> tokens;
    for (std::string token; in >> token;) {
        tokens.push_back(token);
    }
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const std::string& token = tokens[index];
        const auto value_after = [&]() -> u64 {
            return index + 1 < tokens.size() ? std::strtoull(tokens[++index].c_str(), nullptr, 16)
                                             : 0;
        };
        const std::string rest = token.substr(1);
        if (token == "mem") {
            const u64 address = value_after();
            // A store has a value after its address; a load does not.
            if (index + 1 < tokens.size() && tokens[index + 1].rfind("0x", 0) == 0) {
                const std::string& text = tokens[++index];
                commit.stores.push_back(MemoryWrite{address,
                                                    std::strtoull(text.c_str(), nullptr, 16),
                                                    static_cast<unsigned>((text.size() - 2) / 2)});
            }
        } else if (token[0] == 'x' && starts_with_digit(rest)) {
            const u32 number = static_cast<u32>(std::strtoul(rest.c_str(), nullptr, 10));
            commit.x.push_back(Change{number, value_after()});
        } else if (token[0] == 'f' && starts_with_digit(rest)) {
            const u32 number = static_cast<u32>(std::strtoul(rest.c_str(), nullptr, 10));
            commit.f.push_back(Change{number, value_after()});
        } else if (token[0] == 'c' && starts_with_digit(rest)) {
            const u32 number = static_cast<u32>(std::strtoul(rest.c_str(), nullptr, 10));
            commit.csr.push_back(Change{number, value_after()});
        } else {
            std::fprintf(stderr, "unrecognised token '%s' in: %s\n", token.c_str(), line.c_str());
            std::exit(exit_usage);
        }
    }
    return commit;
}

/// Whether an instruction is floating-point arithmetic, done by the host FPU:
/// add, subtract, multiply, divide, square root, the fused operations, and the
/// conversions between formats and from integers. Its flags are best effort.
bool is_host_arithmetic(u32 instruction) {
    const u32 major = instruction & 0x7f;
    if (major == 0x43 || major == 0x47 || major == 0x4b || major == 0x4f) {
        return true;
    }
    if (major != 0x53) {
        return false;
    }
    // Only single and double precision are done by the host; and of the
    // conversions between formats, only those between the two of them. The
    // rest (half precision, rounding to an integer: Zfhmin, Zfa) is exact.
    const u32 funct7 = instruction >> 25;
    const u32 operation = funct7 >> 2;
    const u32 source = (instruction >> 20) & 31;
    if ((funct7 & 3) > 1) {
        return false;
    }
    if (operation == 0x08) {
        return source == ((funct7 & 1) != 0 ? 0u : 1u);
    }
    return operation <= 0x03 || operation == 0x0b || operation == 0x1a;
}

/// Whether two register values are both NaNs, as doubles or as boxed singles.
bool both_nan(u64 a, u64 b) {
    namespace fp = mym::fp;
    const bool boxed = (a >> 32) == 0xffff'ffffu && (b >> 32) == 0xffff'ffffu;
    return boxed ? fp::is_nan(fp::unbox(a)) && fp::is_nan(fp::unbox(b))
                 : fp::is_nan(a) && fp::is_nan(b);
}

constexpr u32 csr_fflags = 0x001;
constexpr u32 csr_fcsr = 0x003;

bool logged(const std::vector<Change>& changes, u32 number) {
    return std::any_of(changes.begin(), changes.end(),
                       [number](const Change& change) { return change.number == number; });
}

/// One record of mym's trace (INT-DBG-004).
struct TraceRecord {
    struct Entry {
        u8 kind = 0;
        unsigned size = 0;
        u32 number = 0;
        u64 address = 0;
        u64 value = 0;
    };
    u8 kind = 0;
    u32 privilege = 0;
    u64 pc = 0;
    u32 instruction = 0;
    std::vector<Entry> changes;
};

/// Takes the records the machine has traced since the last call.
std::vector<TraceRecord> take_trace(mym::Machine& machine) {
    std::vector<TraceRecord> records;
    std::vector<u8> buffer(mym::trace::max_record_size);
    for (;;) {
        const std::size_t size = machine.trace_read(buffer.data(), buffer.size());
        if (size == 0) {
            return records;
        }
        for (std::size_t at = 0; at < size;) {
            const u8* const header = buffer.data() + at;
            TraceRecord record;
            record.kind = header[4];
            record.privilege = header[5];
            record.pc = mym::load_le<u64>(header + 8);
            record.instruction = mym::load_le<u32>(header + 16);
            const u32 count = mym::load_le<u32>(header + 20);
            for (u32 index = 0; index < count; ++index) {
                const u8* const change =
                    header + mym::trace::header_size + index * mym::trace::change_size;
                record.changes.push_back(TraceRecord::Entry{
                    change[0], change[1], mym::load_le<mym::u16>(change + 2),
                    mym::load_le<u64>(change + 8), mym::load_le<u64>(change + 16)});
            }
            records.push_back(std::move(record));
            at += mym::load_le<u32>(header);
        }
    }
}

/// The CSR whose logged write by Spike accounts for a change of `number` in
/// mym's trace. Spike logs a write through a supervisor view under the
/// view's address; the trace reports the register that holds the state.
bool csr_logged(const std::vector<Change>& changes, u32 number) {
    if (logged(changes, number)) {
        return true;
    }
    switch (number) {
    case mym::csr::mstatus:
        return logged(changes, mym::csr::sstatus);
    case mym::csr::mie:
        return logged(changes, mym::csr::sie);
    case mym::csr::mip:
        return logged(changes, mym::csr::sip);
    case mym::csr::fflags:
    case mym::csr::frm:
        return logged(changes, mym::csr::fcsr);
    default:
        return false;
    }
}

int diff(const mym::MachineConfig& config, const std::string& elf_path, const std::string& log_path,
         const std::set<u32>& ignored_csrs, bool strict_fp) {
    const auto elf = read_file(elf_path);
    std::ifstream log(log_path);
    if (!elf || !log) {
        std::fprintf(stderr, "cannot read %s or %s\n", elf_path.c_str(), log_path.c_str());
        return exit_usage;
    }

    mym::Machine machine(config);
    machine.load_elf(*elf);
    machine.set_trace(true);
    mym::Hart& hart = machine.hart(0);

    u64 compared = 0;
    u64 skipped = 0; // instructions of Spike's boot ROM
    bool started = false;
    const auto mismatch = [&](const Commit& commit, const char* what, u64 expected, u64 actual) {
        std::fprintf(stderr,
                     "%s: mismatch at retired instruction %" PRIu64 ", pc 0x%" PRIx64
                     " (0x%08x): %s: spike 0x%" PRIx64 ", mym 0x%" PRIx64 "\n",
                     elf_path.c_str(), compared, commit.pc, commit.instruction, what, expected,
                     actual);
        return exit_fail;
    };

    for (std::string line; std::getline(log, line);) {
        const auto parsed = parse_commit(line);
        if (!parsed) {
            continue;
        }
        const Commit& commit = *parsed;

        if (!started) {
            if (commit.pc != hart.pc) {
                // Spike's boot ROM runs first. Take on the registers it sets,
                // so that both machines enter the program in the same state.
                for (const Change& change : commit.x) {
                    machine.write_register(0, change.number, change.value);
                }
                ++skipped;
                continue;
            }
            started = true;
            machine.write_csr(0, mym::csr::minstret, skipped);
            machine.write_csr(0, mym::csr::mcycle, skipped);
        }

        // Step until an instruction retires; steps that trap retire nothing.
        const u32 rounding_before = hart.frm;
        const std::array<u64, 32> x_before = std::to_array(hart.x);
        const std::array<u64, 32> f_before = std::to_array(hart.f);
        const u64 retired_before = hart.retired();
        for (int traps = 0; hart.retired() == retired_before; ++traps) {
            if (traps > 16) {
                return mismatch(commit, "mym keeps trapping at pc", commit.pc, hart.pc);
            }
            const mym::RunResult result = machine.step(0);
            if (result.reason != mym::StopReason::breakpoint) {
                return mismatch(commit, "unexpected stop reason", 0,
                                static_cast<u64>(result.reason));
            }
        }
        // The trace has a record for each trap on the way and, last, one for
        // the instruction that retired.
        const std::vector<TraceRecord> records = take_trace(machine);
        if (records.empty() || records.back().kind != mym::trace::retired) {
            return mismatch(commit, "no trace record of a retired instruction", 1, 0);
        }
        const TraceRecord& record = records.back();

        if (record.pc != commit.pc) {
            return mismatch(commit, "pc", commit.pc, record.pc);
        }
        if (record.instruction != commit.instruction) {
            return mismatch(commit, "instruction bits", commit.instruction, record.instruction);
        }
        if (record.privilege != commit.privilege) {
            return mismatch(commit, "privilege mode", commit.privilege, record.privilege);
        }
        // The trace must report nothing Spike did not log. What it reports
        // is the machine's state, which is compared with Spike's below.
        for (const TraceRecord::Entry& change : record.changes) {
            bool expected = true;
            switch (change.kind) {
            case mym::trace::integer_register:
                expected = logged(commit.x, change.number);
                break;
            case mym::trace::float_register:
                expected = logged(commit.f, change.number);
                break;
            case mym::trace::csr:
                expected =
                    ignored_csrs.count(change.number) != 0 || csr_logged(commit.csr, change.number);
                break;
            default:
                // Spike does not log what cbo.zero stores.
                expected = (commit.instruction & 0xfff0'7fffu) == 0x0040'200fu ||
                           std::any_of(commit.stores.begin(), commit.stores.end(),
                                       [&](const MemoryWrite& store) {
                                           return store.address == change.address;
                                       });
                break;
            }
            if (!expected) {
                const std::string what = "traced change Spike did not log, kind " +
                                         std::to_string(change.kind) + " number " +
                                         std::to_string(change.number);
                return mismatch(commit, what.c_str(), change.address, change.value);
            }
        }
        // A read of an ignored CSR legitimately differs: adopt Spike's value.
        const bool is_csr_instruction =
            (commit.instruction & 0x7f) == 0x73 && ((commit.instruction >> 12) & 3) != 0;
        if (is_csr_instruction && ignored_csrs.count(commit.instruction >> 20) != 0) {
            for (const Change& change : commit.x) {
                machine.write_register(0, change.number, change.value);
            }
        }
        for (const Change& change : commit.x) {
            if (hart.x[change.number] != change.value) {
                return mismatch(commit, ("x" + std::to_string(change.number)).c_str(), change.value,
                                hart.x[change.number]);
            }
        }
        // VER-DIFF-003: what of this instruction is best effort (BEH-FP-005).
        const bool best_effort_flags = !strict_fp && is_host_arithmetic(commit.instruction);
        const u32 rounding_field = (commit.instruction >> 12) & 7;
        const bool nearest_even = (rounding_field == 7 ? rounding_before : rounding_field) == 0;
        for (const Change& change : commit.f) {
            const u64 actual = hart.f[change.number];
            if (actual == change.value) {
                continue;
            }
            if (best_effort_flags && (!nearest_even || both_nan(actual, change.value))) {
                machine.write_register(0, mym::reg::f0 + change.number, change.value);
                continue;
            }
            return mismatch(commit, ("f" + std::to_string(change.number)).c_str(), change.value,
                            actual);
        }
        for (u32 number = 0; number < 32; ++number) {
            if (hart.x[number] != x_before[number] && !logged(commit.x, number)) {
                return mismatch(commit, ("unlogged change of x" + std::to_string(number)).c_str(),
                                x_before[number], hart.x[number]);
            }
            if (hart.f[number] != f_before[number] && !logged(commit.f, number)) {
                return mismatch(commit, ("unlogged change of f" + std::to_string(number)).c_str(),
                                f_before[number], hart.f[number]);
            }
        }
        if (best_effort_flags) {
            // Take on Spike's flags, logged or not, so that a later read agrees.
            u64 flags = 0;
            if (hart.csr_read(csr_fflags, flags)) {
                for (const Change& change : commit.csr) {
                    if (change.number == csr_fflags) {
                        flags = change.value;
                    }
                }
                machine.write_csr(0, csr_fflags, flags);
            }
        }
        for (const Change& change : commit.csr) {
            if (ignored_csrs.count(change.number) != 0) {
                continue;
            }
            if (best_effort_flags && (change.number == csr_fflags || change.number == csr_fcsr)) {
                continue;
            }
            u64 value = 0;
            if (!hart.csr_read(change.number, value)) {
                return mismatch(commit, ("missing CSR " + std::to_string(change.number)).c_str(),
                                change.value, 0);
            }
            if (value != change.value) {
                return mismatch(commit, ("CSR " + std::to_string(change.number)).c_str(),
                                change.value, value);
            }
        }
        for (const MemoryWrite& store : commit.stores) {
            u64 value = 0;
            if (store.size == 0 || store.size > 8 ||
                !machine.bus().in_ram(store.address, store.size)) {
                continue; // a device, which Spike models differently
            }
            machine.read_memory(store.address, {reinterpret_cast<u8*>(&value), store.size});
            if (value != store.value) {
                return mismatch(commit, "stored value", store.value, value);
            }
        }
        ++compared;
    }

    if (compared == 0) {
        std::fprintf(stderr, "%s: the log has no instructions of the program\n", elf_path.c_str());
        return exit_fail;
    }
    std::printf("%s: %" PRIu64 " instructions match\n", elf_path.c_str(), compared);
    return exit_pass;
}

// --- bench --------------------------------------------------------------------

int bench(const mym::MachineConfig& config, const std::string& elf_path,
          const std::vector<std::pair<u64, std::string>>& raw_images, std::optional<u64> ticks) {
    const auto elf = read_file(elf_path);
    if (!elf) {
        std::fprintf(stderr, "cannot read %s\n", elf_path.c_str());
        return exit_usage;
    }
    mym::Machine machine(config);
    machine.load_elf(*elf);
    for (const auto& [address, path] : raw_images) {
        const auto bytes = read_file(path);
        if (!bytes) {
            std::fprintf(stderr, "cannot read %s\n", path.c_str());
            return exit_usage;
        }
        machine.load_raw(address, *bytes);
    }

    // Long slices, so that what is measured is the machine and not the loop
    // around it.
    constexpr u64 slice_ticks = 1'000'000;
    std::array<u8, 4096> console{};
    std::chrono::steady_clock::duration elapsed{};
    u64 remaining = ticks.value_or(~u64{0});
    bool powered_off = false;
    while (remaining != 0 && !powered_off) {
        const u64 slice = std::min(slice_ticks, remaining);
        const auto before = std::chrono::steady_clock::now();
        const mym::RunResult result = machine.run(slice);
        elapsed += std::chrono::steady_clock::now() - before;
        // What the guest prints is not wanted, and must not pile up.
        while (machine.uart_read(console.data(), console.size()) != 0) {
        }
        switch (result.reason) {
        case mym::StopReason::budget_exhausted:
            remaining -= slice;
            break;
        case mym::StopReason::power_off:
            if (result.exit_code != 0) {
                std::fprintf(stderr, "%s: exit code %u\n", elf_path.c_str(), result.exit_code);
                return exit_fail;
            }
            powered_off = true;
            break;
        default:
            std::fprintf(stderr, "%s: unexpected stop reason %u\n", elf_path.c_str(),
                         static_cast<unsigned>(result.reason));
            return exit_fail;
        }
    }
    if (!ticks && !powered_off) {
        std::fprintf(stderr, "%s: did not power off\n", elf_path.c_str());
        return exit_fail;
    }
    std::printf("retired=%" PRIu64 " seconds=%.6f", machine.hart(0).retired(),
                std::chrono::duration<double>(elapsed).count());
    if (const mym::jit::Jit* const jit = machine.jit()) {
        std::printf(" regions=%" PRIu64 " discards=%" PRIu64, jit->published(), jit->discards());
    }
    std::printf("\n");
    return exit_pass;
}

// --- snapshot -----------------------------------------------------------------

int snapshot(const mym::MachineConfig& config, const std::string& elf_path,
             const std::string& out_path, u64 ticks) {
    const auto elf = read_file(elf_path);
    if (!elf) {
        std::fprintf(stderr, "cannot read %s\n", elf_path.c_str());
        return exit_usage;
    }
    // As little RAM as a machine may have: a seed is to be small.
    mym::MachineConfig small = config;
    small.ram_mib = mym::platform::min_ram_mib;
    mym::Machine machine(small);
    machine.load_elf(*elf);
    machine.run(ticks);
    const std::vector<u8> bytes = machine.snapshot();
    std::ofstream out(out_path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        std::fprintf(stderr, "cannot write %s\n", out_path.c_str());
        return exit_usage;
    }
    return exit_pass;
}

// --- digest -------------------------------------------------------------------

/// The lengths of the slices of a digest run: short and long, prime and
/// round, from a generator that a seed starts, so that a run repeats. They
/// start short and are allowed to grow, so that a guest of a few hundred
/// instructions is cut into many slices and one of a billion into not too
/// many.
class SliceSchedule {
public:
    explicit SliceSchedule(u64 seed) : state_(seed * 0x9e37'79b9'7f4a'7c15u + 1) {}

    /// The next slice in ticks, or 0 for a single step, which also moves
    /// every later boundary along by one instruction.
    u64 next() noexcept {
        static constexpr std::array<u64, 16> lengths = {0,  0,  1,  1,   2,    3,    5,     7,
                                                        11, 13, 64, 100, 1000, 4096, 10007, 65536};
        state_ ^= state_ << 13;
        state_ ^= state_ >> 7;
        state_ ^= state_ << 17;
        if (++count_ % 8 == 0 && limit_ < lengths.back()) {
            limit_ *= 2;
        }
        return std::min(lengths[state_ % lengths.size()], limit_);
    }

private:
    u64 state_;
    u64 count_ = 0;
    u64 limit_ = 1;
};

struct DigestOptions {
    u64 seed = 1;
    u64 max_instructions = 2'000'000'000;
    /// With a value, the run ends, as a pass, once this much guest time has
    /// passed, whatever the guest has reported.
    std::optional<u64> ticks;
    /// RAM is part of every this-many-th boundary's digest; 0 for the last
    /// only.
    u64 memory_every = 0;
    bool trail = false;
    /// The file is a kernel, to be booted with no firmware (BEH-BOOT-007),
    /// and not an ELF.
    bool kernel_boot = false;
    /// At every this-many-th boundary the machine is replaced by one made
    /// from a snapshot of it; 0 for never.
    u64 snapshot_every = 0;
};

int digest(const mym::MachineConfig& config, const std::string& elf_path,
           const std::vector<std::pair<u64, std::string>>& raw_images,
           const DigestOptions& options) {
    const auto elf = read_file(elf_path);
    if (!elf) {
        std::fprintf(stderr, "cannot read %s\n", elf_path.c_str());
        return exit_usage;
    }
    const auto tohost = options.kernel_boot ? std::nullopt : find_symbol(*elf, "tohost");
    // Replaced, with --snapshot-every, by the machine its snapshot makes.
    std::unique_ptr<mym::Machine> machine = std::make_unique<mym::Machine>(config);
    if (options.kernel_boot) {
        machine->load_kernel(*elf);
    } else {
        machine->load_elf(*elf);
    }
    for (const auto& [address, path] : raw_images) {
        const auto bytes = read_file(path);
        if (!bytes) {
            std::fprintf(stderr, "cannot read %s\n", path.c_str());
            return exit_usage;
        }
        machine->load_raw(address, *bytes);
    }

    SliceSchedule schedule(options.seed);
    mym::Digest chain;
    std::array<u8, 4096> console{};
    u64 slices = 0;
    u64 remaining = options.ticks.value_or(~u64{0});
    bool passed = false;
    while (!passed) {
        if (machine->hart(0).retired() >= options.max_instructions) {
            std::fprintf(stderr, "%s: no result after %" PRIu64 " instructions\n", elf_path.c_str(),
                         options.max_instructions);
            return exit_fail;
        }
        const u64 ticks = std::min(schedule.next(), remaining);
        const mym::RunResult result = ticks == 0 ? machine->step(0) : machine->run(ticks);
        ++slices;
        remaining -= result.ticks;
        passed = remaining == 0;

        // Everything a frontend can observe at the boundary: how the slice
        // ended, what the guest printed, and the machine's state.
        chain.add(static_cast<u64>(result.reason));
        chain.add(result.ticks);
        for (std::size_t count = 0;
             (count = machine->uart_read(console.data(), console.size())) != 0;) {
            chain.add(count);
            chain.add(console.data(), count);
        }
        const bool with_memory = options.memory_every != 0 && slices % options.memory_every == 0;
        const u64 state = machine->digest(with_memory);
        chain.add(state);
        if (options.trail) {
            std::printf("%" PRIu64 " clock=%" PRIu64 " state=%016" PRIx64 "\n", slices,
                        machine->hart(0).clock, state);
        }

        switch (result.reason) {
        case mym::StopReason::budget_exhausted:
        case mym::StopReason::idle:
        case mym::StopReason::breakpoint: // the end of a single step
            break;
        case mym::StopReason::power_off:
            if (result.exit_code != 0) {
                std::fprintf(stderr, "%s: exit code %u\n", elf_path.c_str(), result.exit_code);
                return exit_fail;
            }
            passed = true;
            break;
        default:
            std::fprintf(stderr, "%s: unexpected stop reason %u\n", elf_path.c_str(),
                         static_cast<unsigned>(result.reason));
            return exit_fail;
        }
        if (tohost && !passed) {
            const u64 value = read_u64(*machine, *tohost);
            if (value == 1) {
                passed = true;
            } else if (value != 0) {
                std::fprintf(stderr, "%s: failed test %" PRIu64 "\n", elf_path.c_str(), value >> 1);
                return exit_fail;
            }
        }
        if (!passed && options.snapshot_every != 0 && slices % options.snapshot_every == 0) {
            // INT-SNAP-003: the machine made from the snapshot goes on as
            // the one it was taken of would have.
            machine = mym::Machine::restore(machine->snapshot(), config);
        }
    }
    chain.add(machine->digest(true));
    std::printf("digest=%016" PRIx64 " slices=%" PRIu64 " retired=%" PRIu64 "\n", chain.value(),
                slices, machine->hart(0).retired());
    return exit_pass;
}

// --- random -------------------------------------------------------------------

int random_programs(u64 first, u64 seeds, std::size_t words, u64 ticks) {
    std::vector<mym::TierPolicy> policies;
    if (mym::has_jit()) {
        policies = {mym::TierPolicy::jit_forced, mym::TierPolicy::automatic};
    }
    for (u64 seed = first; seed < first + seeds; ++seed) {
        const std::vector<u8> code =
            mymtest::random_code(mymtest::random_choices(seed, words * 16), words);
        const std::vector<u64> reference =
            mymtest::run_random_program(mym::TierPolicy::interpreter_only, code, seed, ticks);
        for (const mym::TierPolicy policy : policies) {
            const std::vector<u64> digests = mymtest::run_random_program(policy, code, seed, ticks);
            if (digests != reference) {
                std::size_t boundary = 0;
                while (boundary < digests.size() && boundary < reference.size() &&
                       digests[boundary] == reference[boundary]) {
                    ++boundary;
                }
                std::fprintf(stderr,
                             "seed %" PRIu64 ": tier policy %s differs from the interpreter at"
                             " slice boundary %zu\n",
                             seed, policy == mym::TierPolicy::jit_forced ? "jit" : "auto",
                             boundary);
                return exit_fail;
            }
        }
    }
    std::printf("seeds=%" PRIu64 " policies=%zu\n", seeds, policies.size() + 1);
    return exit_pass;
}

// --- the command line -----------------------------------------------------------

int usage() {
    std::fputs(
        "usage: mymharness run <elf> [--max-instructions <n>]\n"
        "       mymharness diff <elf> <spike-commit-log> [--strict-fp] [--ignore-csr <number>]...\n"
        "       mymharness bench <elf> [--raw <address>=<file>]... [--ticks <n>]\n"
        "       mymharness digest <elf> [--raw <address>=<file>]... [--seed <n>] [--per-tick <n>]\n"
        "                         [--kernel-boot]\n"
        "                         [--max-instructions <n>] [--ticks <n>] [--memory-every <n>]\n"
        "                         [--trail] [--snapshot-every <n>]\n"
        "       mymharness snapshot <elf> <file> [--ticks <n>]\n"
        "       mymharness random [--seeds <n>] [--first <n>] [--words <n>] [--ticks <n>]\n"
        "       mymharness tiers\n"
        "each of the first five also takes --tier <auto|interpreter|jit> and\n"
        "--jit-threshold <n>\n",
        stderr);
    return exit_usage;
}

/// A command line, taken apart: the words that are not options, and each
/// option with its value. An option that may be given more than once keeps
/// every value.
struct CommandLine {
    std::vector<std::string> words;
    std::vector<std::pair<std::string, std::string>> options;
    bool valid = true;

    /// The values of an option, which are removed: what is left at the end
    /// is what the command did not expect.
    std::vector<std::string> take(std::string_view name) {
        std::vector<std::string> values;
        for (auto option = options.begin(); option != options.end();) {
            if (option->first == name) {
                values.push_back(std::move(option->second));
                option = options.erase(option);
            } else {
                ++option;
            }
        }
        return values;
    }

    /// The value of an option given at most once, as a number.
    std::optional<u64> number(std::string_view name) {
        const std::vector<std::string> values = take(name);
        if (values.size() > 1) {
            valid = false;
        }
        if (values.empty()) {
            return std::nullopt;
        }
        return std::strtoull(values[0].c_str(), nullptr, 0);
    }

    bool flag(std::string_view name) { return !take(name).empty(); }
};

CommandLine parse(const std::vector<std::string>& arguments) {
    static constexpr std::array<std::string_view, 3> flags = {"--strict-fp", "--trail",
                                                              "--kernel-boot"};
    CommandLine line;
    for (std::size_t index = 0; index < arguments.size(); ++index) {
        const std::string& argument = arguments[index];
        if (argument.rfind("--", 0) != 0) {
            line.words.push_back(argument);
        } else if (std::find(flags.begin(), flags.end(), argument) != flags.end()) {
            line.options.emplace_back(argument, "");
        } else if (index + 1 < arguments.size()) {
            line.options.emplace_back(argument, arguments[++index]);
        } else {
            line.valid = false;
        }
    }
    return line;
}

/// The images of --raw <address>=<file> options, or nothing if one is
/// malformed.
std::optional<std::vector<std::pair<u64, std::string>>> raw_images_of(CommandLine& line) {
    std::vector<std::pair<u64, std::string>> images;
    for (const std::string& image : line.take("--raw")) {
        const std::size_t equals = image.find('=');
        if (equals == std::string::npos) {
            return std::nullopt;
        }
        images.emplace_back(std::strtoull(image.c_str(), nullptr, 0), image.substr(equals + 1));
    }
    return images;
}

int tiers() {
    std::puts("interpreter");
    if (mym::has_jit()) {
        // Without a JIT these would be the interpreter again.
        std::puts("auto");
        std::puts("jit");
    }
    return exit_pass;
}

int command(CommandLine& line) {
    if (line.words.empty()) {
        return usage();
    }
    const std::string name = line.words[0];
    const std::size_t operands = line.words.size() - 1;
    if (name == "tiers") {
        return operands == 0 && line.options.empty() ? tiers() : usage();
    }

    if (name == "random" && operands == 0) {
        const u64 first = line.number("--first").value_or(1);
        const u64 seeds = line.number("--seeds").value_or(200);
        const u64 words = line.number("--words").value_or(192);
        const u64 ticks = line.number("--ticks").value_or(3000);
        if (!line.valid || !line.options.empty() || words == 0 || words > 8192) {
            return usage();
        }
        return random_programs(first, seeds, static_cast<std::size_t>(words), ticks);
    }

    mym::MachineConfig config;
    if (const std::optional<u64> threshold = line.number("--jit-threshold")) {
        config.jit_threshold = static_cast<u32>(std::min<u64>(*threshold, 0xffff));
    }
    for (const std::string& tier : line.take("--tier")) {
        if (tier == "auto") {
            config.tier_policy = mym::TierPolicy::automatic;
        } else if (tier == "interpreter") {
            config.tier_policy = mym::TierPolicy::interpreter_only;
        } else if (tier == "jit") {
            config.tier_policy = mym::TierPolicy::jit_forced;
        } else {
            return usage();
        }
    }

    if (name == "run" && operands == 1) {
        const u64 max_instructions = line.number("--max-instructions").value_or(50'000'000);
        if (!line.valid || !line.options.empty()) {
            return usage();
        }
        return run(config, line.words[1], max_instructions);
    }
    if (name == "diff" && operands == 2) {
        std::set<u32> ignored_csrs;
        for (const std::string& number : line.take("--ignore-csr")) {
            ignored_csrs.insert(static_cast<u32>(std::strtoul(number.c_str(), nullptr, 0)));
        }
        const bool strict_fp = line.flag("--strict-fp");
        if (!line.valid || !line.options.empty()) {
            return usage();
        }
        return diff(config, line.words[1], line.words[2], ignored_csrs, strict_fp);
    }
    if (name == "snapshot" && operands == 2) {
        const u64 ticks = line.number("--ticks").value_or(10);
        if (!line.valid || !line.options.empty()) {
            return usage();
        }
        return snapshot(config, line.words[1], line.words[2], ticks);
    }
    if (name == "bench" && operands == 1) {
        const auto raw_images = raw_images_of(line);
        const std::optional<u64> ticks = line.number("--ticks");
        if (!raw_images || !line.valid || !line.options.empty()) {
            return usage();
        }
        return bench(config, line.words[1], *raw_images, ticks);
    }
    if (name == "digest" && operands == 1) {
        const auto raw_images = raw_images_of(line);
        DigestOptions options;
        options.seed = line.number("--seed").value_or(options.seed);
        options.max_instructions =
            line.number("--max-instructions").value_or(options.max_instructions);
        options.memory_every = line.number("--memory-every").value_or(options.memory_every);
        options.snapshot_every = line.number("--snapshot-every").value_or(options.snapshot_every);
        options.ticks = line.number("--ticks");
        options.trail = line.flag("--trail");
        options.kernel_boot = line.flag("--kernel-boot");
        if (const std::optional<u64> per_tick = line.number("--per-tick")) {
            config.instructions_per_tick = static_cast<u32>(*per_tick);
        }
        if (!raw_images || !line.valid || !line.options.empty()) {
            return usage();
        }
        return digest(config, line.words[1], *raw_images, options);
    }
    return usage();
}

} // namespace

int main(int argc, char** argv) {
    try {
        CommandLine line = parse(std::vector<std::string>(argv + 1, argv + argc));
        return line.valid ? command(line) : usage();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "mymharness: %s\n", error.what());
        return exit_usage;
    }
}
