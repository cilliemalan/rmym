#include "core/kernel.hpp"

#include <algorithm>

#include "core/error.hpp"

namespace mym {

namespace {

// The header, as Linux documents it (Documentation/arch/riscv/boot-image-header.rst):
// two instructions, then little-endian fields.
constexpr std::size_t header_size = 64;
constexpr std::size_t offset_text_offset = 8;
constexpr std::size_t offset_image_size = 16;
constexpr std::size_t offset_flags = 24;
constexpr std::size_t offset_magic = 56;
constexpr u32 magic = 0x0543'5352; // "RSC\x05"
constexpr u64 flag_big_endian = 1;

} // namespace

KernelImage parse_kernel(std::span<const u8> file) {
    if (file.size() < header_size || load_le<u32>(file.data() + offset_magic) != magic) {
        throw Error(ErrorCode::invalid_image, "not a RISC-V kernel image");
    }
    if ((load_le<u64>(file.data() + offset_flags) & flag_big_endian) != 0) {
        throw Error(ErrorCode::invalid_image, "the kernel is big-endian");
    }
    KernelImage image;
    image.load_offset = load_le<u64>(file.data() + offset_text_offset);
    // A header from before the field existed leaves it zero.
    image.memory_size = std::max<u64>(load_le<u64>(file.data() + offset_image_size), file.size());
    return image;
}

} // namespace mym
