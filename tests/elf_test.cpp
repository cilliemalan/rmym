// The ELF loader, including malformed input (INT-OP-002, BEH-SEC-001).

#include "core/elf.hpp"
#include "core/error.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

#include <vector>

using mym::u16;
using mym::u32;
using mym::u64;
using mym::u8;
using mymtest::ram_base;

namespace {

template <typename T>
void put(std::vector<u8>& bytes, std::size_t offset, T value) {
    mym::store_le(bytes.data() + offset, value);
}

struct Segment {
    u64 address;
    std::vector<u8> data;
    u64 memory_size;
};

/// A minimal ELF64 RISC-V executable with the given loadable segments.
std::vector<u8> make_elf(u64 entry, const std::vector<Segment>& segments) {
    constexpr std::size_t header_size = 64;
    constexpr std::size_t program_header_size = 56;
    std::size_t data_offset = header_size + segments.size() * program_header_size;
    std::vector<u8> elf(data_offset);
    elf[0] = 0x7f;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[4] = 2; // 64-bit
    elf[5] = 1; // little-endian
    elf[6] = 1;
    put<u16>(elf, 16, 2);   // executable
    put<u16>(elf, 18, 243); // RISC-V
    put<u32>(elf, 20, 1);
    put<u64>(elf, 24, entry);
    put<u64>(elf, 32, header_size);
    put<u16>(elf, 52, header_size);
    put<u16>(elf, 54, program_header_size);
    put<u16>(elf, 56, static_cast<u16>(segments.size()));
    for (std::size_t index = 0; index < segments.size(); ++index) {
        const Segment& segment = segments[index];
        const std::size_t header = header_size + index * program_header_size;
        put<u32>(elf, header, 1); // PT_LOAD
        put<u32>(elf, header + 4, 7);
        put<u64>(elf, header + 8, data_offset);
        put<u64>(elf, header + 16, segment.address);
        put<u64>(elf, header + 24, segment.address);
        put<u64>(elf, header + 32, segment.data.size());
        put<u64>(elf, header + 40, segment.memory_size);
        put<u64>(elf, header + 48, 0x1000);
        elf.insert(elf.end(), segment.data.begin(), segment.data.end());
        data_offset += segment.data.size();
    }
    return elf;
}

std::vector<u8> simple_elf() {
    return make_elf(ram_base + 4, {{ram_base, {1, 2, 3, 4, 5, 6, 7, 8}, 16}});
}

bool rejected(const std::vector<u8>& elf) {
    try {
        mym::parse_elf(elf);
        return false;
    } catch (const mym::Error& error) {
        EXPECT_EQ(error.code(), mym::ErrorCode::invalid_image);
        return true;
    }
}

} // namespace

TEST(Elf, ParsesSegmentsAndEntry) {
    const std::vector<u8> elf = make_elf(
        ram_base + 4, {{ram_base, {1, 2, 3, 4}, 4}, {ram_base + 0x1000, {9}, 0x100}, {0, {}, 0}});
    const mym::ElfImage image = mym::parse_elf(elf);
    EXPECT_EQ(image.entry, ram_base + 4);
    ASSERT_EQ(image.segments.size(), 2u) << "an empty segment is skipped";
    EXPECT_EQ(image.segments[0].address, ram_base);
    EXPECT_EQ(image.segments[0].data.size(), 4u);
    EXPECT_EQ(image.segments[0].data[3], 4);
    EXPECT_EQ(image.segments[1].memory_size, 0x100u);
    EXPECT_EQ(image.segments[1].data[0], 9);
}

// INT-OP-002: only a 64-bit little-endian RISC-V executable is accepted.
TEST(Elf, RejectsOtherKindsOfFile) {
    EXPECT_TRUE(rejected({}));
    EXPECT_TRUE(rejected(std::vector<u8>(64, 0)));

    const auto with = [](std::size_t offset, u8 value) {
        std::vector<u8> elf = simple_elf();
        elf[offset] = value;
        return elf;
    };
    EXPECT_FALSE(rejected(simple_elf()));
    EXPECT_TRUE(rejected(with(0, 0x7e))) << "magic";
    EXPECT_TRUE(rejected(with(4, 1))) << "32-bit";
    EXPECT_TRUE(rejected(with(5, 2))) << "big-endian";
    EXPECT_TRUE(rejected(with(16, 1))) << "a relocatable object, not an executable";
    EXPECT_FALSE(rejected(with(16, 3)))
        << "a position-independent executable, as stock OpenSBI is (BEH-BOOT-005)";
    EXPECT_TRUE(rejected(with(18, 62))) << "x86-64";
    EXPECT_TRUE(rejected(with(54, 32))) << "program header size";
}

TEST(Elf, RejectsOffsetsOutsideTheFile) {
    std::vector<u8> elf = simple_elf();
    put<u64>(elf, 32, elf.size()); // program headers start at the end
    EXPECT_TRUE(rejected(elf));

    elf = simple_elf();
    put<u64>(elf, 32, ~u64{0} - 8); // would wrap
    EXPECT_TRUE(rejected(elf));

    elf = simple_elf();
    put<u16>(elf, 56, 0xffff); // escape value for the count
    EXPECT_TRUE(rejected(elf));

    elf = simple_elf();
    put<u64>(elf, 64 + 8, elf.size() - 4); // segment data runs off the end
    EXPECT_TRUE(rejected(elf));

    elf = simple_elf();
    put<u64>(elf, 64 + 8, ~u64{0} - 2); // would wrap
    EXPECT_TRUE(rejected(elf));

    elf = simple_elf();
    put<u64>(elf, 64 + 40, 4); // smaller in memory than in the file
    EXPECT_TRUE(rejected(elf));

    elf = simple_elf();
    put<u32>(elf, 64, 2); // not loadable: nothing to load
    EXPECT_TRUE(rejected(elf));
}

// VER-FUZZ-001 in miniature: no truncation or single corrupted byte of a valid
// file may do anything but parse or be rejected.
TEST(Elf, SurvivesTruncationAndCorruption) {
    const std::vector<u8> valid = simple_elf();
    for (std::size_t length = 0; length < valid.size(); ++length) {
        const std::vector<u8> truncated(valid.begin(),
                                        valid.begin() + static_cast<std::ptrdiff_t>(length));
        EXPECT_TRUE(rejected(truncated)) << length;
    }
    for (std::size_t offset = 0; offset < valid.size(); ++offset) {
        for (const u8 value : {u8{0x00}, u8{0xff}, u8{0x80}}) {
            std::vector<u8> corrupted = valid;
            corrupted[offset] = value;
            try {
                const mym::ElfImage image = mym::parse_elf(corrupted);
                for (const mym::ElfSegment& segment : image.segments) {
                    EXPECT_LE(segment.data.size(), segment.memory_size);
                }
            } catch (const mym::Error& error) {
                EXPECT_EQ(error.code(), mym::ErrorCode::invalid_image);
            }
        }
    }
}

// BEH-BOOT-001: the first ELF provides the entry point; bss is zero.
TEST(Elf, LoadsIntoAMachine) {
    mym::Machine machine(mymtest::small_config());
    machine.load_raw(ram_base + 0x2000, std::vector<u8>(16, 0xee));
    machine.load_elf(make_elf(ram_base + 0x2004, {{ram_base + 0x2000, {1, 2, 3, 4}, 12}}));
    machine.load_elf(make_elf(ram_base + 0x9999, {{ram_base + 0x3000, {5}, 1}}));
    EXPECT_EQ(machine.hart(0).pc, ram_base + 0x2004) << "the first ELF's entry";

    u8 bytes[16];
    machine.read_memory(ram_base + 0x2000, bytes);
    EXPECT_EQ(bytes[0], 1);
    EXPECT_EQ(bytes[3], 4);
    EXPECT_EQ(bytes[4], 0) << "the part beyond the file contents is zeroed";
    EXPECT_EQ(bytes[11], 0);
    EXPECT_EQ(bytes[12], 0xee) << "and nothing beyond the segment is touched";

    machine.set_entry(ram_base + 0x3000);
    EXPECT_EQ(machine.hart(0).pc, ram_base + 0x3000);
}

// INT-OP-002: an image that does not fit is refused without changing the machine.
TEST(Elf, RefusesAnImageThatDoesNotFitAndChangesNothing) {
    mym::Machine machine(mymtest::small_config());
    const std::vector<u8> elf =
        make_elf(ram_base + 0x100, {{ram_base + 0x100, {1, 2, 3, 4}, 4},
                                    {ram_base + mym::platform::mib - 2, {1, 2, 3, 4}, 4}});
    try {
        machine.load_elf(elf);
        FAIL() << "expected the image to be refused";
    } catch (const mym::Error& error) {
        EXPECT_EQ(error.code(), mym::ErrorCode::invalid_image);
    }
    u8 bytes[4];
    machine.read_memory(ram_base + 0x100, bytes);
    EXPECT_EQ(bytes[0], 0) << "the first segment was not loaded either";
    EXPECT_EQ(machine.hart(0).pc, ram_base);

    // A segment whose address and size would wrap.
    try {
        machine.load_elf(make_elf(ram_base, {{~u64{0} - 1, {1, 2, 3, 4}, 4}}));
        FAIL() << "expected the image to be refused";
    } catch (const mym::Error& error) {
        EXPECT_EQ(error.code(), mym::ErrorCode::invalid_image);
    }
    try {
        machine.load_elf(make_elf(ram_base, {{ram_base, {1}, ~u64{0}}}));
        FAIL() << "expected the image to be refused";
    } catch (const mym::Error& error) {
        EXPECT_EQ(error.code(), mym::ErrorCode::invalid_image);
    }
}
