#pragma once

#include <span>

#include "core/bits.hpp"

namespace mym {

/// What the header of a kernel says about where it goes (BEH-BOOT-007).
struct KernelImage {
    /// Where the first byte of the file belongs, as an offset from the start
    /// of RAM. It is also where the kernel is entered.
    u64 load_offset = 0;
    /// How much memory the kernel occupies from there on: the file, and what
    /// follows it that the kernel clears and uses before it knows of anything
    /// else in RAM. Never less than the size of the file.
    u64 memory_size = 0;
};

/// Reads the header of a flat RISC-V boot image, the `Image` a Linux build
/// produces. The file is untrusted. Throws Error(invalid_image) if it has no
/// such header or is not little-endian; whether it fits in RAM is for the
/// caller to say.
KernelImage parse_kernel(std::span<const u8> file);

} // namespace mym
