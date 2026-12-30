// The mym command line (INT-CLI-001 to INT-CLI-005). It has no user
// interface: `mym run` connects the guest's UART to standard input and output
// and exits with the guest's exit code.
#include <mym/mym.h>

#include "container/common.hpp"
#include "container_run.hpp"
#include "host_stdio.hpp"
#include "image.hpp"
#include "serve.hpp"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr int exit_ok = 0;
/// Guest exit codes above this are reported as this, so that the statuses
/// beyond it always mean mym itself failed.
constexpr int exit_guest_max = 124;
/// Any failure of mym itself: bad usage, an image that cannot be loaded, a
/// fatal error, or a guest that can never run again.
constexpr int exit_failure = 125;

/// Guest time per slice: 10 ms at the nominal 10 MHz. Input reaches the guest
/// at slice boundaries, so this bounds input latency in guest time.
constexpr std::uint64_t slice_ticks = 100'000;

void print_usage(std::FILE* stream) {
    std::fputs(
        "Usage: mym run [options] <elf>...\n"
        "       mym run [options] --kernel <image>\n"
        "       mym run [options] --container <layout> [--] [arguments]\n"
        "       mym serve\n"
        "       mym image flatten <layout> -o <file>\n"
        "       mym --help | --version\n"
        "\n"
        "serve hosts one machine for another program, which drives it through the\n"
        "control protocol on standard input and output.\n"
        "\n"
        "image flatten writes the root disk of a container image, an OCI image layout\n"
        "for linux/riscv64, as one read-only EROFS file system.\n"
        "\n"
        "run loads the images into a machine, connects its UART to standard input\n"
        "and output, and runs until the guest powers off. It exits with the guest's\n"
        "exit code (codes above 124 become 124), or with 125 if mym itself fails.\n"
        "\n"
        "The ELF images are everything that runs, firmware first. With --kernel\n"
        "there is no firmware: mym starts the kernel itself and is its SBI.\n"
        "\n"
        "Options for run:\n"
        "  --harts <n>                    Number of harts, 1 to 64 (default 1)\n"
        "  --ram <MiB>                    RAM size, 1 to 65536 (default 256)\n"
        "  --instructions-per-tick <n>    Retired instructions per timer tick (default 100)\n"
        "  --tier <auto|interpreter|jit>  Which tier executes guest code (default auto)\n"
        "  --raw <address>=<file>         Also load a file of raw bytes at an address\n"
        "  --entry <address>              Start here instead of at the first ELF's entry\n"
        "  --kernel <file>                Boot this kernel, a RISC-V Linux Image, with no\n"
        "                                 firmware; not with an ELF or --entry\n"
        "  --initrd <file>                The initial RAM disk, named in the device tree\n"
        "  --append <text>                The command line, given in the device tree\n"
        "  --disk <file>[,ro|,commit]     A disk, from a raw file; up to four, in order.\n"
        "                                 The guest's writes never reach the file, and\n"
        "                                 are gone when mym exits, unless the disk is\n"
        "                                 given with ,commit: then they are written to\n"
        "                                 the file when the guest powers off. With ,ro\n"
        "                                 the guest cannot write to the disk at all\n"
        "  --disk-capacity <size>         How much the guest may write to each disk that\n"
        "                                 follows before its writes fail: bytes, or with\n"
        "                                 K, M or G, in whole 4 KiB blocks (default 1G)\n"
        "  --stdin-first                  Read all of standard input before starting, so\n"
        "                                 that a run with piped input is repeatable\n"
        "\n"
        "With --container the machine runs a container image: an OCI image layout for\n"
        "linux/riscv64, a directory or a tar archive. Its layers become a read-only\n"
        "disk, a kernel is booted on it, and the image's command is the one thing run,\n"
        "with the console as its input and output. mym exits with its exit code. What\n"
        "it writes is gone with the machine, but for what it writes to a volume.\n"
        "  --container <layout>           Run this image. Not with an ELF, --disk, --raw\n"
        "                                 or --entry. Arguments replace the image's Cmd\n"
        "  --entrypoint <program>         In place of the image's Entrypoint and Cmd\n"
        "  --env <name>=<value>           A variable of the environment, over the image's\n"
        "  --workdir <path>               The working directory, in place of the image's\n"
        "  --user <user>[:<group>]        Who to run as, by number or by a name the image\n"
        "                                 knows, in place of the image's\n"
        "  --volume <file>:<path>[:ro]    A disk file holding an ext4 file system, mounted\n"
        "                                 at the path; up to three. What is written to it\n"
        "                                 is kept when the command ends, unless it is :ro\n"
        "  --no-cache                     Make the image's disk anew, and do not keep it\n"
        "  --verbose                      Let the kernel's messages through\n"
        "  --kernel, --initrd             The kernel and the init to boot, in place of\n"
        "                                 those in $MYM_SHARE or share/mym beside mym\n",
        stream);
}

struct RawImage {
    std::uint64_t address = 0;
    std::string path;
};

struct DiskOption {
    std::string path;
    std::uint32_t flags = 0;
    std::uint64_t write_capacity = 0;
};

struct Options {
    mym_machine_config config{};
    std::vector<DiskOption> disks;
    std::vector<std::string> elf_paths;
    std::vector<RawImage> raw_images;
    std::optional<std::uint64_t> entry;
    std::optional<std::string> kernel_path;
    std::optional<std::string> initrd_path;
    std::optional<std::string> command_line;
    bool stdin_first = false;
    /// A container run (INT-CLI-008), and what was made ready for it: the
    /// initramfs with the run's settings, in place of a file's.
    std::optional<mymcli::ContainerOptions> container;
    std::optional<std::vector<char>> initrd_bytes;
};

std::optional<std::uint64_t> parse_number(std::string_view text) {
    const std::string owned(text);
    if (owned.empty() || owned[0] == '-' || owned[0] == '+') {
        return std::nullopt;
    }
    char* end = nullptr;
    errno = 0;
    const unsigned long long value = std::strtoull(owned.c_str(), &end, 0);
    if (errno != 0 || end != owned.c_str() + owned.size()) {
        return std::nullopt;
    }
    return value;
}

/// A size in bytes, or in the units K, M and G of 1024 bytes and up.
std::optional<std::uint64_t> parse_size(std::string_view text) {
    unsigned shift = 0;
    if (!text.empty()) {
        switch (text.back()) {
        case 'K':
        case 'k':
            shift = 10;
            break;
        case 'M':
        case 'm':
            shift = 20;
            break;
        case 'G':
        case 'g':
            shift = 30;
            break;
        default:
            break;
        }
        if (shift != 0) {
            text.remove_suffix(1);
        }
    }
    const auto number = parse_number(text);
    if (!number || *number > (UINT64_MAX >> shift)) {
        return std::nullopt;
    }
    return *number << shift;
}

/// Parses the arguments after `run`. Prints a message and returns nullopt if
/// they are wrong.
std::optional<Options> parse_run_options(int argc, char** argv) {
    Options options;
    mym_machine_config_init(&options.config);
    std::uint64_t disk_capacity = 0; // the library's default

    const auto fail = [](const std::string& message) -> std::optional<Options> {
        std::fprintf(stderr, "mym: %s\n", message.c_str());
        return std::nullopt;
    };

    mymcli::ContainerOptions container;
    bool container_options = false; // one that means nothing without --container
    for (int index = 0; index < argc; ++index) {
        const std::string_view argument = argv[index];
        // In a container run, what follows the options is the command's:
        // from the first word that is no option, or from `--`, to the end.
        if (!container.layout.empty() &&
            (argument == "--" || argument.empty() || argument[0] != '-')) {
            for (index += argument == "--" ? 1 : 0; index < argc; ++index) {
                container.arguments.emplace_back(argv[index]);
            }
            break;
        }
        if (argument.empty() || argument[0] != '-') {
            options.elf_paths.emplace_back(argument);
            continue;
        }
        if (argument == "--stdin-first") {
            options.stdin_first = true;
            continue;
        }
        if (argument == "--no-cache" || argument == "--verbose") {
            (argument == "--verbose" ? container.verbose : container.no_cache) = true;
            container_options = true;
            continue;
        }
        // Everything else takes a value.
        if (index + 1 >= argc) {
            return fail("option " + std::string(argument) + " needs a value");
        }
        const std::string_view value = argv[++index];
        if (argument == "--harts") {
            const auto number = parse_number(value);
            if (!number || *number > UINT32_MAX) {
                return fail("--harts needs a number");
            }
            options.config.hart_count = static_cast<std::uint32_t>(*number);
        } else if (argument == "--ram") {
            const auto number = parse_number(value);
            if (!number) {
                return fail("--ram needs a number of mebibytes");
            }
            options.config.ram_mib = *number;
        } else if (argument == "--instructions-per-tick") {
            const auto number = parse_number(value);
            if (!number || *number > UINT32_MAX) {
                return fail("--instructions-per-tick needs a number");
            }
            options.config.instructions_per_tick = static_cast<std::uint32_t>(*number);
        } else if (argument == "--tier") {
            if (value == "auto") {
                options.config.tier_policy = MYM_TIER_AUTO;
            } else if (value == "interpreter") {
                options.config.tier_policy = MYM_TIER_INTERPRETER_ONLY;
            } else if (value == "jit") {
                options.config.tier_policy = MYM_TIER_JIT_FORCED;
            } else {
                return fail("--tier needs auto, interpreter or jit");
            }
        } else if (argument == "--entry") {
            options.entry = parse_number(value);
            if (!options.entry) {
                return fail("--entry needs an address");
            }
        } else if (argument == "--kernel") {
            options.kernel_path = std::string(value);
        } else if (argument == "--initrd") {
            options.initrd_path = std::string(value);
        } else if (argument == "--append") {
            options.command_line = std::string(value);
        } else if (argument == "--disk") {
            // INT-CLI-007. Only the last comma can begin a word of ours: a
            // file's name may have commas of its own.
            DiskOption disk;
            disk.path = std::string(value);
            disk.write_capacity = disk_capacity;
            const std::size_t comma = value.rfind(',');
            const std::string_view word =
                comma == std::string_view::npos ? std::string_view() : value.substr(comma + 1);
            if (word == "ro" || word == "commit") {
                disk.flags = word == "ro" ? MYM_DISK_READ_ONLY : MYM_DISK_COMMIT;
                disk.path.resize(comma);
            }
            if (disk.path.empty()) {
                return fail("--disk needs <file>, <file>,ro or <file>,commit");
            }
            if (options.disks.size() == MYM_MAX_DISKS) {
                return fail("a machine has at most four disks");
            }
            options.disks.push_back(std::move(disk));
        } else if (argument == "--disk-capacity") {
            const auto size = parse_size(value);
            if (!size || *size == 0) {
                return fail("--disk-capacity needs a size, such as 64M");
            }
            disk_capacity = *size;
        } else if (argument == "--container") {
            if (value.empty()) {
                return fail("--container needs an image layout");
            }
            container.layout = std::string(value);
        } else if (argument == "--entrypoint" || argument == "--workdir" || argument == "--user") {
            (argument == "--entrypoint" ? container.entrypoint
             : argument == "--workdir"  ? container.working_directory
                                        : container.user) = std::string(value);
            container_options = true;
        } else if (argument == "--env" || argument == "--volume") {
            (argument == "--env" ? container.environment : container.volumes).emplace_back(value);
            container_options = true;
        } else if (argument == "--raw") {
            const std::size_t separator = value.find('=');
            const auto address = separator == std::string_view::npos
                                     ? std::nullopt
                                     : parse_number(value.substr(0, separator));
            if (!address || separator + 1 == value.size()) {
                return fail("--raw needs <address>=<file>");
            }
            options.raw_images.push_back(
                RawImage{*address, std::string(value.substr(separator + 1))});
        } else {
            return fail("unknown option " + std::string(argument));
        }
    }
    if (!container.layout.empty()) {
        // INT-CLI-008: the machine of a container run is made for it.
        if (!options.elf_paths.empty() || !options.raw_images.empty() || options.entry ||
            !options.disks.empty()) {
            return fail("--container is not given with an image, --raw, --entry or --disk");
        }
        options.container = std::move(container);
        return options;
    }
    if (container_options) {
        return fail("--entrypoint, --env, --workdir, --user, --volume, --no-cache and --verbose "
                    "are for a run with --container");
    }
    if (options.elf_paths.empty() && options.raw_images.empty() && !options.kernel_path) {
        return fail("run needs at least one image");
    }
    return options;
}

std::optional<std::vector<char>> read_file(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    std::vector<char> bytes((std::istreambuf_iterator<char>(file)),
                            std::istreambuf_iterator<char>());
    if (file.bad()) {
        return std::nullopt;
    }
    return bytes;
}

/// Standard input, read on its own thread so that the machine never waits for
/// it. Shared with a detached thread, so it is never destroyed.
class Input {
public:
    void start() {
        std::thread([this] { read_all(); }).detach();
    }

    /// Reads standard input to its end on the calling thread.
    void read_all() {
        for (;;) {
            const int byte = std::getc(stdin);
            const std::lock_guard lock(mutex_);
            if (byte == EOF) {
                closed_ = true;
                changed_.notify_all();
                return;
            }
            pending_.push_back(static_cast<char>(byte));
            changed_.notify_all();
        }
    }

    /// Takes what has arrived. With `wait`, blocks until something has arrived
    /// or input has ended. Returns false if nothing arrived and nothing will.
    bool take(std::vector<char>& out, bool wait) {
        std::unique_lock lock(mutex_);
        if (wait) {
            changed_.wait(lock, [this] { return !pending_.empty() || closed_; });
        }
        out.swap(pending_);
        pending_.clear();
        return !out.empty() || !closed_;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<char> pending_;
    bool closed_ = false;
};

/// What the guest transmits, on its way to standard output. In a container
/// run it is watched for the word by which the init says that it is ready
/// for input, which is taken out of it (INT-CTR-011).
class Output {
public:
    explicit Output(std::string_view marker) : marker_(marker), ready_(marker.empty()) {}

    /// Whether the guest is ready to be given input.
    bool ready() const noexcept { return ready_; }

    void write(const char* bytes, std::size_t size) {
        if (ready_) {
            std::fwrite(bytes, 1, size, stdout);
            return;
        }
        held_.append(bytes, size);
        const std::size_t found = held_.find(marker_);
        if (found != std::string::npos) {
            ready_ = true;
            held_.erase(found, marker_.size());
            std::fwrite(held_.data(), 1, held_.size(), stdout);
            held_.clear();
            return;
        }
        // All of it goes on but an end that may be the start of the word.
        std::size_t keep = std::min(held_.size(), marker_.size() - 1);
        while (keep != 0 && held_.compare(held_.size() - keep, keep, marker_, 0, keep) != 0) {
            --keep;
        }
        std::fwrite(held_.data(), 1, held_.size() - keep, stdout);
        held_.erase(0, held_.size() - keep);
    }

    /// What was held back, when there is to be no more.
    void finish() {
        std::fwrite(held_.data(), 1, held_.size(), stdout);
        held_.clear();
        std::fflush(stdout);
    }

private:
    std::string marker_;
    bool ready_;
    std::string held_;
};

/// Copies what the guest has transmitted to standard output.
bool forward_output(mym_machine* machine, Output& output) {
    char buffer[4096];
    for (;;) {
        std::size_t size = 0;
        if (mym_machine_uart_read(machine, buffer, sizeof(buffer), &size) != MYM_OK) {
            return false;
        }
        if (size == 0) {
            break;
        }
        output.write(buffer, size);
    }
    std::fflush(stdout);
    return true;
}

int fail(const char* what, mym_status status) {
    std::fprintf(stderr, "mym: %s: %s\n", what, mym_status_string(status));
    return exit_failure;
}

int run_machine(mym_machine* machine, const Options& options) {
    for (const std::string& path : options.elf_paths) {
        const auto bytes = read_file(path);
        if (!bytes) {
            std::fprintf(stderr, "mym: cannot read %s\n", path.c_str());
            return exit_failure;
        }
        const mym_status status = mym_machine_load_elf(machine, bytes->data(), bytes->size());
        if (status != MYM_OK) {
            return fail(path.c_str(), status);
        }
    }
    for (const RawImage& image : options.raw_images) {
        const auto bytes = read_file(image.path);
        if (!bytes) {
            std::fprintf(stderr, "mym: cannot read %s\n", image.path.c_str());
            return exit_failure;
        }
        const mym_status status =
            mym_machine_load_raw(machine, image.address, bytes->data(), bytes->size());
        if (status != MYM_OK) {
            return fail(image.path.c_str(), status);
        }
    }
    if (options.entry) {
        const mym_status status = mym_machine_set_entry(machine, *options.entry);
        if (status != MYM_OK) {
            return fail("cannot set the entry point", status);
        }
    }
    if (options.kernel_path) {
        const auto bytes = read_file(*options.kernel_path);
        if (!bytes) {
            std::fprintf(stderr, "mym: cannot read %s\n", options.kernel_path->c_str());
            return exit_failure;
        }
        const mym_status status = mym_machine_load_kernel(machine, bytes->data(), bytes->size());
        if (status != MYM_OK) {
            return fail(options.kernel_path->c_str(), status);
        }
    }
    if (options.initrd_bytes) {
        const mym_status status = mym_machine_load_initrd(machine, options.initrd_bytes->data(),
                                                          options.initrd_bytes->size());
        if (status != MYM_OK) {
            return fail("cannot load the initramfs", status);
        }
    } else if (options.initrd_path) {
        const auto bytes = read_file(*options.initrd_path);
        if (!bytes) {
            std::fprintf(stderr, "mym: cannot read %s\n", options.initrd_path->c_str());
            return exit_failure;
        }
        const mym_status status = mym_machine_load_initrd(machine, bytes->data(), bytes->size());
        if (status != MYM_OK) {
            return fail(options.initrd_path->c_str(), status);
        }
    }
    if (options.command_line) {
        const mym_status status =
            mym_machine_set_command_line(machine, options.command_line->c_str());
        if (status != MYM_OK) {
            return fail("cannot set the command line", status);
        }
    }

    auto* const input = new Input; // shared with a detached thread; never freed
    if (options.stdin_first) {
        input->read_all();
    } else {
        input->start();
    }

    Output output(options.container ? mymcli::container_ready : std::string_view());
    const struct Flush {
        Output& output;
        ~Flush() { output.finish(); }
    } flush{output};
    std::vector<char> incoming;
    bool wait_for_input = false;
    for (;;) {
        // Input reaches the guest only here, between slices (BEH-TIME-006),
        // and in a container run not before the init is ready for it.
        const bool more_may_come =
            !output.ready() || input->take(incoming, wait_for_input && output.ready());
        if (wait_for_input && output.ready() && !more_may_come) {
            std::fputs("mym: the guest is idle and there is no more input\n", stderr);
            return exit_failure;
        }
        wait_for_input = false;
        if (!incoming.empty()) {
            const mym_status status =
                mym_machine_uart_write(machine, incoming.data(), incoming.size());
            if (status != MYM_OK) {
                return fail("cannot deliver input", status);
            }
        }

        mym_run_result result{};
        const mym_status status = mym_machine_run(machine, slice_ticks, &result);
        if (status != MYM_OK) {
            return fail("cannot run", status);
        }
        if (!forward_output(machine, output)) {
            return fail("cannot collect output", MYM_ERROR_INTERNAL);
        }

        switch (result.reason) {
        case MYM_STOP_POWER_OFF:
            // INT-CLI-007: what the guest wrote to a disk given with
            // ,commit is kept, now that it has powered off.
            for (std::size_t disk = 0; disk < options.disks.size(); ++disk) {
                if ((options.disks[disk].flags & MYM_DISK_COMMIT) == 0) {
                    continue;
                }
                const mym_status committed =
                    mym_machine_disk_commit(machine, static_cast<std::uint32_t>(disk));
                if (committed != MYM_OK) {
                    return fail(options.disks[disk].path.c_str(), committed);
                }
            }
            return result.exit_code > static_cast<std::uint32_t>(exit_guest_max)
                       ? exit_guest_max
                       : static_cast<int>(result.exit_code);
        case MYM_STOP_FATAL_ERROR:
            std::fputs("mym: fatal error in the machine\n", stderr);
            return exit_failure;
        case MYM_STOP_HOST_ERROR:
            std::fputs("mym: the host failed to read a disk file\n", stderr);
            return exit_failure;
        case MYM_STOP_IDLE:
            // Nothing can happen until there is input, so wait for it rather
            // than spin. Input given up front has all been delivered by now.
            wait_for_input = true;
            break;
        default:
            break;
        }
    }
}

int run(int argc, char** argv) {
    auto options = parse_run_options(argc, argv);
    if (!options) {
        return exit_failure;
    }
    // A container run is a kernel boot of a machine with the image's root
    // disk and its volumes: what it needs is found and made here, and the
    // rest is a run like any other (INT-CTR-001).
    std::string temporary_root_disk;
    if (options->container) {
        try {
            mymcli::ContainerPlan plan = mymcli::prepare_container(
                *options->container, options->kernel_path, options->initrd_path);
            options->kernel_path = std::move(plan.kernel_path);
            options->initrd_bytes = std::move(plan.initrd);
            options->command_line =
                plan.command_line + (options->command_line ? " " + *options->command_line : "");
            for (mymcli::ContainerDisk& disk : plan.disks) {
                options->disks.push_back(DiskOption{std::move(disk.path), disk.flags, 0});
            }
            temporary_root_disk = std::move(plan.temporary_root_disk);
        } catch (const mymcli::container::Failure& failure) {
            std::fprintf(stderr, "mym: %s: %s\n", options->container->layout.c_str(),
                         failure.what());
            return exit_failure;
        } catch (const std::exception& error) {
            std::fprintf(stderr, "mym: %s: %s\n", options->container->layout.c_str(), error.what());
            return exit_failure;
        }
    }
    const struct Cleanup {
        const std::string& path;
        ~Cleanup() {
            if (!path.empty()) {
                std::error_code ignored;
                std::filesystem::remove(
                    std::filesystem::path(std::u8string(path.begin(), path.end())), ignored);
            }
        }
    } cleanup{temporary_root_disk};
    mymcli::use_binary_stdio();

    mym_machine_config config = options->config;
    std::vector<mym_disk_config> disks;
    for (const DiskOption& disk : options->disks) {
        disks.push_back(mym_disk_config{disk.path.c_str(), disk.flags, disk.write_capacity});
    }
    config.disks = disks.data();
    config.disk_count = static_cast<std::uint32_t>(disks.size());

    mym_machine* machine = nullptr;
    const mym_status status = mym_machine_create(&config, &machine);
    if (status != MYM_OK) {
        return fail("cannot create the machine", status);
    }
    const int code = run_machine(machine, *options);
    mym_machine_destroy(machine);
    return code;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(stderr);
        return exit_failure;
    }
    const std::string_view command = argv[1];
    int code = exit_failure;
    if (command == "--help" && argc == 2) {
        print_usage(stdout);
        code = exit_ok;
    } else if (command == "--version" && argc == 2) {
        std::printf("mym %s\n", mym_version());
        code = exit_ok;
    } else if (command == "run") {
        code = run(argc - 2, argv + 2);
    } else if (command == "image") {
        code = mymcli::image_command(argc - 2, argv + 2);
    } else if (command == "serve" && argc == 2) {
        code = mymcli::serve();
    } else {
        print_usage(stderr);
    }

    // A thread may still be blocked reading standard input, which would hold
    // up a normal exit. Everything of ours is flushed, so leave directly.
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(code);
}
