#pragma once

// The machine-process mode of mym (INT-CLI-002): a loop that decodes a
// request of the control protocol, calls the C API, and encodes the reply
// (INT-GEN-002). Like the rest of the command line it uses only mym.h.

#include <mym/mym.h>

#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace mymcli {

/// The state of one conversation with a frontend: whether the handshake has
/// happened, and the one machine the process hosts (INT-PROTO-009).
class Session {
public:
    Session() = default;
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    /// Carries out one request and returns the payload of its reply, which
    /// begins with a mym_status (INT-PROTO-005). Never throws on bad input:
    /// a payload that is malformed, a type that is unknown, or a request
    /// that is out of place gets an error status (INT-PROTO-007).
    std::vector<std::uint8_t> handle(std::uint16_t type, std::span<const std::uint8_t> payload);

    /// Asks the slice in progress, or the next one, to end. The one member
    /// that may be called from another thread while handle() runs
    /// (INT-PROTO-006). Returns the status a stop request is replied to with.
    mym_status request_stop();

    /// Whether the conversation is over: the handshake was refused, or the
    /// machine was destroyed.
    bool finished() const noexcept { return finished_; }

private:
    mym_status create(std::span<const std::uint8_t> payload);
    mym_status restore(std::span<const std::uint8_t> payload);
    mym_status restore_disk(std::span<const std::uint8_t> payload);

    bool greeted_ = false;
    bool finished_ = false;
    /// Whether a machine was ever created; it can be created only once.
    bool created_ = false;
    /// The pieces of a snapshot received so far, for restore.
    std::vector<std::uint8_t> restoring_;
    /// The disk files named so far for it, in order: a path and its flags.
    std::vector<std::string> restoring_paths_;
    std::vector<std::uint32_t> restoring_flags_;
    /// Guards the pointer, not the machine: request_stop reads it from
    /// another thread.
    std::mutex machine_mutex_;
    mym_machine* machine_ = nullptr;
};

/// Serves the control protocol on standard input and output until standard
/// input closes or the conversation finishes. Returns the exit status.
int serve();

} // namespace mymcli
