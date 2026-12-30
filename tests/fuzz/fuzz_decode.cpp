// Fuzzes the instruction decoder (VER-FUZZ-001, IMP-SEAM-003): for every
// word of the input, the tables must give the answer the table of
// instructions gives, and the operands must be the word's own fields.
#include "core/decode.hpp"
#include "core/rvc.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

namespace {

void check(mym::u32 word) {
    const mym::Op op = mym::classify(word);
    if (op != mym::classify_reference(word)) {
        std::abort();
    }
    const mym::Decoded decoded = mym::decode(word);
    if (decoded.op != op) {
        std::abort();
    }
    if (op == mym::Op::illegal) {
        if (decoded != mym::Decoded{}) {
            std::abort();
        }
        return;
    }
    if ((word & mym::info(op).mask) != mym::info(op).match) {
        std::abort();
    }
    // A field is either the word's or zero.
    if ((decoded.rd != 0 && decoded.rd != mym::rd_of(word)) ||
        (decoded.rs1 != 0 && decoded.rs1 != mym::rs1_of(word)) ||
        (decoded.rs2 != 0 && decoded.rs2 != mym::rs2_of(word)) ||
        (decoded.rs3 != 0 && decoded.rs3 != mym::rs3_of(word)) ||
        (decoded.rm != 0 && decoded.rm != mym::funct3_of(word))) {
        std::abort();
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    for (std::size_t index = 0; index + 4 <= size; index += 4) {
        check(mym::load_le<mym::u32>(data + index));
    }
    // Whatever a compressed instruction expands to is an instruction.
    for (std::size_t index = 0; index + 2 <= size; index += 2) {
        const mym::u32 expanded = mym::expand_compressed(mym::load_le<mym::u16>(data + index));
        if (expanded != 0) {
            if (mym::classify(expanded) == mym::Op::illegal) {
                std::abort();
            }
            check(expanded);
        }
    }
    return 0;
}
