#include "container_run.hpp"

#include "container/flatten.hpp"
#include "container/json.hpp"
#include "container/layout.hpp"
#include "host_paths.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

namespace mymcli {

namespace {

using container::Failure;
using container::Json;

/// The most volumes a run may have: a machine has four disks, and the root
/// disk is one (INT-CTR-012).
constexpr std::size_t max_volumes = 3;

std::filesystem::path host_path(const std::string& path) {
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}

std::string utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

bool is_file(const std::string& path) {
    std::error_code error;
    return std::filesystem::is_regular_file(host_path(path), error);
}

std::vector<char> read_file(const std::string& path) {
    std::ifstream file(host_path(path), std::ios::binary);
    if (!file) {
        throw Failure("cannot read " + path);
    }
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void add_record(std::vector<char>& out, std::string_view name, const std::string& value) {
    if (value.find('\0') != std::string::npos) {
        throw Failure("a setting of the run has a NUL in it");
    }
    out.insert(out.end(), name.begin(), name.end());
    out.push_back('\0');
    out.insert(out.end(), value.begin(), value.end());
    out.push_back('\0');
}

/// A cpio archive, in the format the kernel unpacks, of one file.
std::vector<char> cpio_of(const std::string& name, const std::vector<char>& data) {
    std::vector<char> out;
    const auto entry = [&out](const std::string& entry_name, std::uint32_t mode,
                              const std::vector<char>& contents) {
        char header[111];
        // The magic, and thirteen fields of eight hexadecimal digits: the
        // inode, the mode, the owner and group, the links, the time, the
        // size, four device numbers, the length of the name, and a check.
        std::snprintf(header, sizeof(header),
                      "070701%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X%08X", 1u, mode, 0u,
                      0u, 1u, 0u, static_cast<unsigned>(contents.size()), 0u, 0u, 0u, 0u,
                      static_cast<unsigned>(entry_name.size() + 1), 0u);
        out.insert(out.end(), header, header + 110);
        out.insert(out.end(), entry_name.begin(), entry_name.end());
        out.push_back('\0');
        out.resize((out.size() + 3) / 4 * 4);
        out.insert(out.end(), contents.begin(), contents.end());
        out.resize((out.size() + 3) / 4 * 4);
    };
    entry(name, 0100600, data);
    entry("TRAILER!!!", 0, {});
    out.resize((out.size() + 511) / 512 * 512);
    return out;
}

/// The kernel or the initramfs: the one named, or else the one in the
/// directory MYM_SHARE names, or else in share/mym beside the directory of
/// the executable (INT-CTR-006).
std::string find_shared(const char* name, const std::optional<std::string>& given) {
    if (given) {
        return *given;
    }
    std::vector<std::string> places;
    if (const std::string share = environment_variable("MYM_SHARE"); !share.empty()) {
        places.push_back(share);
    }
    if (const std::string beside = executable_directory(); !beside.empty()) {
        places.push_back(utf8(host_path(beside).parent_path() / "share" / "mym"));
    }
    for (const std::string& place : places) {
        const std::string candidate = utf8(host_path(place) / name);
        if (is_file(candidate)) {
            return candidate;
        }
    }
    std::string message = std::string("there is no ") + name + " for a container run";
    for (const std::string& place : places) {
        message += "\n  looked in " + place;
    }
    throw Failure(message + "\n  guest/container/build.py builds one; --kernel and --initrd, or "
                            "MYM_SHARE, say where it is");
}

/// The root disk of an image: the cache's, made now if it is not there, or
/// one made for this run (INT-CTR-005).
std::string root_disk_of(const container::Layout& layout, const container::Image& image,
                         bool no_cache, std::string& temporary) {
    std::error_code error;
    if (!no_cache) {
        std::string cache = environment_variable("MYM_CACHE");
        if (cache.empty()) {
            const std::string user = user_cache_directory();
            cache = user.empty() ? std::string() : utf8(host_path(user) / "mym");
        }
        if (!cache.empty()) {
            // By the format of what is kept as well as by the image, so that
            // a mym that writes root disks otherwise does not find these.
            const std::filesystem::path directory = host_path(cache) / "root-disks-1";
            const std::filesystem::path disk = directory / (image.manifest_digest + ".erofs");
            if (std::filesystem::is_regular_file(disk, error)) {
                return utf8(disk);
            }
            std::filesystem::create_directories(directory, error);
            if (!error) {
                container::flatten(layout, image, utf8(disk));
                return utf8(disk);
            }
        }
        // No cache to be had: as if none had been asked for.
    }
    std::random_device random;
    const std::filesystem::path directory = std::filesystem::temp_directory_path(error);
    if (error) {
        throw Failure("the host has nowhere to put a root disk");
    }
    temporary = utf8(directory / ("mym-root-" + std::to_string(random()) + "-" +
                                  std::to_string(random()) + ".erofs"));
    container::flatten(layout, image, temporary);
    return temporary;
}

} // namespace

std::vector<char> container_settings(const ContainerOptions& options, const Json& config) {
    std::vector<char> out;

    // INT-CTR-007: the image's Entrypoint and then its Cmd; arguments on the
    // command line replace Cmd, and --entrypoint the Entrypoint, and Cmd
    // with it, since Cmd was written for the entrypoint the image had.
    std::vector<std::string> command = options.entrypoint
                                           ? std::vector<std::string>{*options.entrypoint}
                                           : config.strings("Entrypoint");
    const std::vector<std::string> rest = !options.arguments.empty() ? options.arguments
                                          : options.entrypoint       ? std::vector<std::string>()
                                                                     : config.strings("Cmd");
    command.insert(command.end(), rest.begin(), rest.end());
    if (command.empty()) {
        throw Failure("the image has no command, and none was given");
    }
    for (const std::string& argument : command) {
        add_record(out, "arg", argument);
    }

    // The image's environment, with each variable given on the command line
    // in place of the image's of that name.
    std::vector<std::string> environment = config.strings("Env");
    for (const std::string& variable : options.environment) {
        const std::size_t equals = variable.find('=');
        if (equals == std::string::npos || equals == 0) {
            throw Failure("--env needs <name>=<value>, not " + variable);
        }
        const std::string name = variable.substr(0, equals + 1);
        std::erase_if(environment, [&](const std::string& other) {
            return other.compare(0, name.size(), name) == 0;
        });
        environment.push_back(variable);
    }
    for (const std::string& variable : environment) {
        add_record(out, "env", variable);
    }

    const std::string directory =
        options.working_directory ? *options.working_directory : config.text("WorkingDir");
    if (!directory.empty()) {
        if (directory[0] != '/') {
            throw Failure("the working directory must begin at the root: " + directory);
        }
        add_record(out, "cwd", directory);
    }
    const std::string user = options.user ? *options.user : config.text("User");
    if (!user.empty()) {
        add_record(out, "user", user);
    }
    add_record(out, "hostname", "mym");

    if (options.volumes.size() > max_volumes) {
        throw Failure("a container run has at most three volumes");
    }
    for (const std::string& volume : options.volumes) {
        // <file>:<path>, perhaps with :ro after it. The file's own name may
        // have colons in it, as a drive's letter does; the path has none.
        std::string rest_of = volume;
        const bool read_only = rest_of.size() > 3 && rest_of.ends_with(":ro");
        if (read_only) {
            rest_of.resize(rest_of.size() - 3);
        }
        const std::size_t colon = rest_of.rfind(':');
        if (colon == std::string::npos || colon == 0 || colon + 1 >= rest_of.size() ||
            rest_of[colon + 1] != '/') {
            throw Failure("--volume needs <file>:<path>, the path from the root: " + volume);
        }
        add_record(out, "volume", (read_only ? "ro:" : "rw:") + rest_of.substr(colon + 1));
    }
    return out;
}

ContainerPlan prepare_container(const ContainerOptions& options,
                                const std::optional<std::string>& kernel,
                                const std::optional<std::string>& initrd) {
    ContainerPlan plan;
    const container::Layout layout(options.layout);
    const container::Image image = container::find_image(layout);

    // What the init is to run, before anything is made: a run that cannot
    // be is refused without a root disk being written for it.
    const Json* const config = image.config.find("config");
    const std::vector<char> settings =
        container_settings(options, config != nullptr ? *config : Json());

    plan.kernel_path = find_shared("kernel", kernel);
    plan.initrd = read_file(find_shared("initramfs", initrd));
    // INT-CTR-008: the settings are a file of a second archive after the
    // initramfs, which the kernel unpacks beside the init.
    plan.initrd.resize((plan.initrd.size() + 3) / 4 * 4);
    const std::vector<char> archive = cpio_of("mym-run", settings);
    plan.initrd.insert(plan.initrd.end(), archive.begin(), archive.end());

    // INT-CTR-011: only what the command writes, unless asked for more.
    plan.command_line =
        options.verbose ? "earlycon=sbi console=ttyS0" : "console=ttyS0 quiet loglevel=0";

    plan.disks.push_back(
        ContainerDisk{root_disk_of(layout, image, options.no_cache, plan.temporary_root_disk), 1u});
    for (const std::string& volume : options.volumes) {
        std::string rest = volume;
        const bool read_only = rest.size() > 3 && rest.ends_with(":ro");
        if (read_only) {
            rest.resize(rest.size() - 3);
        }
        // INT-CTR-012: committed at the power-off, unless it is read-only.
        plan.disks.push_back(ContainerDisk{rest.substr(0, rest.rfind(':')), read_only ? 1u : 2u});
    }
    return plan;
}

} // namespace mymcli
