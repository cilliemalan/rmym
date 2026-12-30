#include "core/devices/power.hpp"

#include "core/hart.hpp"
#include "core/snapshot.hpp"

namespace mym {

namespace {

constexpr u32 command_fail = 0x3333; // power off with the code in the upper half
constexpr u32 command_pass = 0x5555; // power off with code 0
constexpr u32 command_reset = 0x7777;

} // namespace

bool Power::read(Hart& /*hart*/, u64 /*offset*/, unsigned /*size*/, u64& value) {
    value = 0;
    return true;
}

void Power::ask(Hart& hart, PowerRequest request, u32 exit_code) noexcept {
    if (asked_.exchange(true, std::memory_order_seq_cst)) {
        return; // the first request stands
    }
    exit_code_.store(exit_code, std::memory_order_relaxed);
    hart_.store(hart.id(), std::memory_order_relaxed);
    request_.store(request, std::memory_order_release);
    hart.end_burst();
}

bool Power::write(Hart& hart, u64 offset, unsigned /*size*/, u64 value) {
    if (offset != 0) {
        return true;
    }
    const u32 command = static_cast<u32>(value) & 0xffff;
    const u32 code = (static_cast<u32>(value) >> 16) & 0xffff;
    if (command == command_pass || command == command_fail) {
        ask(hart, PowerRequest::power_off, command == command_fail ? code : 0);
    } else if (command == command_reset) {
        ask(hart, PowerRequest::reset);
    }
    return true;
}

void Power::reset() {
    request_.store(PowerRequest::none, std::memory_order_release);
    exit_code_.store(0, std::memory_order_relaxed);
    hart_.store(0, std::memory_order_relaxed);
    asked_.store(false, std::memory_order_seq_cst);
}

void Power::save(SnapshotWriter& out) const {
    out.word(static_cast<u32>(request()));
    out.word(exit_code());
    out.word(hart());
}

void Power::load(SnapshotReader& in) {
    const u32 request = in.word();
    snapshot::require(request <= static_cast<u32>(PowerRequest::reset),
                      "the power device was asked for nothing there is");
    exit_code_.store(in.word(), std::memory_order_relaxed);
    hart_.store(in.word(), std::memory_order_relaxed);
    asked_.store(request != 0, std::memory_order_seq_cst);
    request_.store(static_cast<PowerRequest>(request), std::memory_order_release);
}

} // namespace mym
