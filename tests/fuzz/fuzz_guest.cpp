// Fuzzes the machine with a guest: the input is the code it starts in
// (BEH-SEC-001, BEH-SEC-002). Whatever the guest does, every slice ends, with
// and without the trace, and nothing outside the machine is touched, which
// the sanitizers watch for.
#include "core/error.hpp"
#include "core/machine.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    mym::MachineConfig config;
    config.ram_mib = mym::platform::min_ram_mib;
    mym::Machine machine(config);
    try {
        machine.load_raw(mym::platform::ram_base, std::span<const mym::u8>(data, size));
        std::array<mym::u8, 4096> buffer{};
        for (int slice = 0; slice < 4; ++slice) {
            if (machine.run(20).reason == mym::StopReason::power_off) {
                return 0;
            }
            while (machine.uart_read(buffer.data(), buffer.size()) != 0) {
            }
        }
        machine.set_trace(true);
        for (int slice = 0; slice < 2; ++slice) {
            if (machine.run(1).reason == mym::StopReason::power_off) {
                return 0;
            }
            while (machine.trace_read(buffer.data(), buffer.size()) != 0) {
            }
        }
        machine.digest(true);
    } catch (const mym::Error&) { // NOLINT(bugprone-empty-catch): an image too large for RAM
    }
    return 0;
}
