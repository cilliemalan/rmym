#pragma once

// `mym image`: what the command line does with a container image short of
// running it (INT-CLI-009).

namespace mymcli {

/// Carries out `mym image <arguments>` and returns the exit status: 0, or
/// 125 with a message on standard error.
int image_command(int argc, char** argv);

} // namespace mymcli
