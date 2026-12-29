#pragma once

#include "core/bits.hpp"

namespace mym {

/// Expands a 16-bit compressed instruction (RV64C with F and D) to the 32-bit
/// instruction it stands for. Returns 0, which is never a valid instruction,
/// for an encoding that is reserved or not implemented.
u32 expand_compressed(u16 instruction) noexcept;

/// The expansion of every 16-bit pattern, indexed by the instruction. Built on
/// first use. Entries for patterns that are not compressed instructions (low
/// two bits both set) are 0.
const u32* compressed_table();

} // namespace mym
