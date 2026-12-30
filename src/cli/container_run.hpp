#pragma once

// What `mym run --container` does before there is a machine (INT-CTR-001 to
// INT-CTR-012): finds the image, its root disk, the kernel and the init, and
// settles what the init is to run. The machine it then makes is an ordinary
// one, with ordinary disks.

#include "container/json.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mymcli {

/// What the init writes to the console once it takes input as it is: until
/// then a terminal's habits would change what the command is sent. `mym`
/// holds input back until it has seen this, and does not print it
/// (INT-CTR-011).
inline constexpr std::string_view container_ready = "\033_mym-ready\033\\";

/// What the command line says of a container run.
struct ContainerOptions {
    /// The image layout: a directory or a tar archive.
    std::string layout;
    /// Arguments after the options, which replace the image's Cmd.
    std::vector<std::string> arguments;
    std::optional<std::string> entrypoint;
    /// NAME=value, each over the image's own of that name.
    std::vector<std::string> environment;
    std::optional<std::string> working_directory;
    std::optional<std::string> user;
    /// <file>:<path>, or <file>:<path>:ro.
    std::vector<std::string> volumes;
    bool no_cache = false;
    bool verbose = false;
};

/// A disk of the machine: a file and the flags of mym.h.
struct ContainerDisk {
    std::string path;
    std::uint32_t flags = 0;
};

/// What the machine of a container run is made of and booted with.
struct ContainerPlan {
    std::string kernel_path;
    /// The initramfs, with the settings of this run appended (INT-CTR-008).
    std::vector<char> initrd;
    std::string command_line;
    /// The root disk, read-only, and then the volumes.
    std::vector<ContainerDisk> disks;
    /// A root disk made for this run alone, to be removed after it; empty
    /// if the root disk is the cache's.
    std::string temporary_root_disk;
};

/// Prepares a container run. `kernel` and `initrd` are what --kernel and
/// --initrd named, if they did. Throws container::Failure, with a message
/// for the user, if the image, the kernel or the initramfs cannot be had.
ContainerPlan prepare_container(const ContainerOptions& options,
                                const std::optional<std::string>& kernel,
                                const std::optional<std::string>& initrd);

/// The settings of a run as the init reads them: records of a name and a
/// value, each ended by a NUL (INT-CTR-007, INT-CTR-008). `config` is the
/// `config` object of the image's configuration. Throws container::Failure
/// for a setting no run can have.
std::vector<char> container_settings(const ContainerOptions& options,
                                     const container::Json& config);

} // namespace mymcli
