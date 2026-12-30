#pragma once

// What the reading of a container image and the writing of a root disk
// share (INT-CTR, IMP-CTR-001). Nothing here, or beside it, depends on the
// machine: it is code of the command line alone.

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace mymcli::container {

using Bytes = std::vector<std::uint8_t>;

/// Thrown when a container image cannot be read or a root disk cannot be
/// written: the image is malformed, is not one mym runs, or the host failed.
/// A container image is untrusted (IMP-CTR-002): whatever is wrong with one
/// ends here, as a message, and nowhere else.
class Failure : public std::runtime_error {
public:
    explicit Failure(const std::string& what) : std::runtime_error(what) {}
};

} // namespace mymcli::container
