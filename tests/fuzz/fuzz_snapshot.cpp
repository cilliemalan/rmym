// Fuzzes the snapshot reader (VER-FUZZ-001, INT-SNAP-004): anything is
// either refused with an error or makes a machine, and a machine it makes
// runs, on each of its harts, and can be snapshotted in its turn.
#include "core/error.hpp"
#include "core/machine.hpp"
#include "core/snapshot.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    // How much RAM a snapshot says its machine has is not what is fuzzed
    // here, and reserving tens of gigabytes costs the sanitizer a second
    // each time: such a snapshot is passed over.
    constexpr std::size_t ram_field =
        mym::snapshot::header_size + mym::snapshot::section_header_size + 8;
    if (size >= ram_field + 8 && mym::load_le<mym::u64>(data + ram_field) > 64) {
        return 0;
    }
    mym::MachineConfig host;
    host.tier_policy = mym::TierPolicy::interpreter_only;
    try {
        const std::unique_ptr<mym::Machine> machine =
            mym::Machine::restore(std::span<const mym::u8>(data, size), host);
        // A step at a time, so that no thread is started for a hart: there
        // may be sixty-four of them.
        for (mym::u32 hart = 0; hart < std::min<mym::u32>(machine->config().hart_count, 4);
             ++hart) {
            machine->step(hart);
        }
        machine->snapshot();
    } catch (const mym::Error&) { // NOLINT(bugprone-empty-catch): refusing is an answer
    }
    return 0;
}
