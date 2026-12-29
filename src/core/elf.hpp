#pragma once

#include <span>
#include <vector>

#include "core/bits.hpp"

namespace mym {

/// One loadable segment of an ELF file.
struct ElfSegment {
    /// Guest physical address the segment is loaded at.
    u64 address = 0;
    /// The segment's bytes in the file; a view into the parsed buffer.
    std::span<const u8> data;
    /// Size in memory. The part beyond `data` is zero.
    u64 memory_size = 0;
};

struct ElfImage {
    u64 entry = 0;
    std::vector<ElfSegment> segments;
};

/// Parses a 64-bit little-endian RISC-V executable. The file is untrusted:
/// every offset and size is checked. Throws Error(invalid_image) if it is not
/// such a file or is malformed (INT-OP-002). Segments refer into `file`.
ElfImage parse_elf(std::span<const u8> file);

} // namespace mym
