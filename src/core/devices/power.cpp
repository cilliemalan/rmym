#include "core/devices/power.hpp"

#include "core/hart.hpp"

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

bool Power::write(Hart& hart, u64 offset, unsigned /*size*/, u64 value) {
    if (offset != 0 || request() != PowerRequest::none) {
        return true; // the first request stands
    }
    const u32 command = static_cast<u32>(value) & 0xffff;
    const u32 code = (static_cast<u32>(value) >> 16) & 0xffff;
    if (command == command_pass || command == command_fail) {
        exit_code_.store(command == command_fail ? code : 0, std::memory_order_relaxed);
        request_.store(PowerRequest::power_off, std::memory_order_release);
        hart.end_burst();
    } else if (command == command_reset) {
        request_.store(PowerRequest::reset, std::memory_order_release);
        hart.end_burst();
    }
    return true;
}

void Power::reset() {
    request_.store(PowerRequest::none, std::memory_order_release);
    exit_code_.store(0, std::memory_order_relaxed);
}

} // namespace mym
