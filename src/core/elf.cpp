#include "core/elf.hpp"

#include "core/error.hpp"

namespace mym {

namespace {

constexpr std::size_t header_size = 64;
constexpr std::size_t program_header_size = 56;
constexpr u16 type_executable = 2;
constexpr u16 type_position_independent = 3;
constexpr u16 machine_riscv = 243;
constexpr u32 segment_load = 1;
constexpr u16 program_header_count_escape = 0xffff;

[[noreturn]] void reject(const char* why) {
    throw Error(ErrorCode::invalid_image, why);
}

template <typename T>
T field(std::span<const u8> bytes, std::size_t offset) noexcept {
    return load_le<T>(bytes.data() + offset);
}

} // namespace

ElfImage parse_elf(std::span<const u8> file) {
    if (file.size() < header_size) {
        reject("ELF file is too short");
    }
    if (file[0] != 0x7f || file[1] != 'E' || file[2] != 'L' || file[3] != 'F') {
        reject("not an ELF file");
    }
    if (file[4] != 2 || file[5] != 1 || file[6] != 1) {
        reject("ELF file is not 64-bit little-endian");
    }
    // A position-independent executable is loaded at the addresses it states
    // and is not relocated: firmware built that way, such as OpenSBI,
    // relocates itself.
    const u16 type = field<u16>(file, 16);
    if (type != type_executable && type != type_position_independent) {
        reject("ELF file is not an executable");
    }
    if (field<u16>(file, 18) != machine_riscv) {
        reject("ELF file is not for RISC-V");
    }

    ElfImage image;
    image.entry = field<u64>(file, 24);
    const u64 table_offset = field<u64>(file, 32);
    const u16 entry_size = field<u16>(file, 54);
    const u16 entry_count = field<u16>(file, 56);
    if (entry_count == program_header_count_escape) {
        reject("ELF file has too many program headers");
    }
    if (entry_count != 0 && entry_size != program_header_size) {
        reject("ELF program headers have an unexpected size");
    }
    const u64 table_size = u64{entry_count} * program_header_size;
    if (table_offset > file.size() || table_size > file.size() - table_offset) {
        reject("ELF program headers lie outside the file");
    }

    for (u16 index = 0; index < entry_count; ++index) {
        const auto header =
            file.subspan(static_cast<std::size_t>(table_offset) + index * program_header_size,
                         program_header_size);
        if (field<u32>(header, 0) != segment_load) {
            continue;
        }
        const u64 offset = field<u64>(header, 8);
        const u64 physical_address = field<u64>(header, 24);
        const u64 file_size = field<u64>(header, 32);
        const u64 memory_size = field<u64>(header, 40);
        if (memory_size == 0) {
            continue;
        }
        if (file_size > memory_size) {
            reject("ELF segment is larger in the file than in memory");
        }
        if (offset > file.size() || file_size > file.size() - offset) {
            reject("ELF segment lies outside the file");
        }
        image.segments.push_back(ElfSegment{
            physical_address,
            file.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(file_size)),
            memory_size});
    }
    if (image.segments.empty()) {
        reject("ELF file has nothing to load");
    }
    return image;
}

} // namespace mym
