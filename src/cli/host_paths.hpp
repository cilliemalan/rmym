#pragma once

// Where things are on the host, for a container run (INT-CTR-005,
// INT-CTR-006). One implementation, with what differs between hosts kept
// together in host_paths.cpp.

#include <string>

namespace mymcli {

/// The directory the running executable is in, as UTF-8, or nothing if the
/// host will not say.
std::string executable_directory();

/// The directory a user's caches are kept in on this host, as UTF-8, or
/// nothing if the environment names none.
std::string user_cache_directory();

/// The value of a variable of the environment, as UTF-8; nothing if it is
/// not set.
std::string environment_variable(const char* name);

} // namespace mymcli
