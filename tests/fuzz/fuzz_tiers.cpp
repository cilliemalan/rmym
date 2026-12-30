// Fuzzes tier equivalence (VER-TIER-003, VER-FUZZ-001): the input chooses a
// program of valid and invalid instructions, with stores into its own code
// and jumps into the middle of instructions, and that program must leave a
// machine in the same state under every tier policy, at every boundary of a
// run cut into awkward slices (VER-TIER-001, BEH-DET-001). The JIT's front
// end, its backend and its runtime are all in the path, under the
// sanitizers.
#include "../random_program.hpp"

#include "core/machine.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (!mym::has_jit() || size < 8) {
        return 0;
    }
    const std::span<const mym::u8> input(data, size);
    mym::u64 seed = 0;
    for (std::size_t index = 0; index < 8; ++index) {
        seed = (seed << 8) | input[index];
    }
    const std::vector<mym::u8> code = mymtest::random_code(input.subspan(8), 192);
    constexpr mym::u64 ticks = 3000;
    const std::vector<mym::u64> reference =
        mymtest::run_random_program(mym::TierPolicy::interpreter_only, code, seed, ticks);
    for (const mym::TierPolicy policy : {mym::TierPolicy::jit_forced, mym::TierPolicy::automatic}) {
        if (mymtest::run_random_program(policy, code, seed, ticks) != reference) {
            std::fprintf(stderr, "tier policy %u differs from the interpreter\n",
                         static_cast<unsigned>(policy));
            std::abort();
        }
    }
    return 0;
}
