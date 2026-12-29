#pragma once

namespace mymcli {

/// Stops the host from translating line endings on standard input and output,
/// which carry the guest's UART bytes unchanged.
void use_binary_stdio();

} // namespace mymcli
