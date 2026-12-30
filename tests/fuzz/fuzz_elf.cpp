// Fuzzes the ELF loader (VER-FUZZ-001, INT-OP-002): any file is either
// loaded or refused with an error, and a machine that loaded one runs.
#include "core/error.hpp"
#include "core/machine.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    mym::MachineConfig config;
    config.ram_mib = mym::platform::min_ram_mib;
    mym::Machine machine(config);
    try {
        machine.load_elf(std::span<const mym::u8>(data, size));
        // The image is placed in memory when the machine first runs.
        machine.run(1);
    } catch (const mym::Error&) { // NOLINT(bugprone-empty-catch): refusing is an answer
    }
    return 0;
}
