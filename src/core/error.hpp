#pragma once

#include <stdexcept>

namespace mym {

/// Why an operation on a machine was refused. Mirrors the C API statuses.
enum class ErrorCode {
    invalid_argument,
    invalid_state,
    unsupported,
    invalid_image,
    not_mapped,
    invalid_snapshot,
    /// The host failed an operation on a disk file.
    host_failure,
    /// A disk file is not the one a snapshot was taken with.
    disk_mismatch,
};

/// Thrown by the core when a request cannot be carried out. A refused request
/// leaves the machine unchanged.
class Error : public std::runtime_error {
public:
    Error(ErrorCode code, const char* what) : std::runtime_error(what), code_(code) {}

    ErrorCode code() const noexcept { return code_; }

private:
    ErrorCode code_;
};

} // namespace mym
