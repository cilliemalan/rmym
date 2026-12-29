// The device tree a machine hands to its guest (BEH-BOOT-003).

#include "core/fdt.hpp"
#include "core/platform.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

using mym::u32;
using mym::u8;

namespace {

u32 be32(const std::vector<u8>& blob, std::size_t offset) {
    return (u32{blob.at(offset)} << 24) | (u32{blob.at(offset + 1)} << 16) |
           (u32{blob.at(offset + 2)} << 8) | u32{blob.at(offset + 3)};
}

/// Every property of a flattened device tree, as "/path/to/node:property" to
/// its raw value. Fails the test if the blob is malformed.
std::map<std::string, std::string> parse(const std::vector<u8>& blob) {
    std::map<std::string, std::string> properties;
    EXPECT_EQ(be32(blob, 0), 0xd00dfeedu);
    EXPECT_EQ(be32(blob, 4), blob.size());
    EXPECT_EQ(be32(blob, 20), 17u);
    const std::size_t structure = be32(blob, 8);
    const std::size_t strings = be32(blob, 12);
    EXPECT_EQ(structure + be32(blob, 36), strings);
    EXPECT_EQ(strings + be32(blob, 32), blob.size());

    std::vector<std::string> path;
    std::size_t at = structure;
    for (;;) {
        const u32 token = be32(blob, at);
        at += 4;
        if (token == 1) { // begin node
            std::string name;
            while (blob.at(at) != 0) {
                name.push_back(static_cast<char>(blob.at(at++)));
            }
            at = (at + 4) & ~std::size_t{3};
            path.push_back(name);
        } else if (token == 2) { // end node
            EXPECT_FALSE(path.empty());
            path.pop_back();
        } else if (token == 3) { // property
            const std::size_t length = be32(blob, at);
            std::size_t name_at = strings + be32(blob, at + 4);
            at += 8;
            std::string name;
            while (blob.at(name_at) != 0) {
                name.push_back(static_cast<char>(blob.at(name_at++)));
            }
            std::string key;
            for (std::size_t index = 1; index < path.size(); ++index) {
                key += "/";
                key += path[index];
            }
            key += ":";
            key += name;
            properties[key] = std::string(blob.begin() + static_cast<std::ptrdiff_t>(at),
                                          blob.begin() + static_cast<std::ptrdiff_t>(at + length));
            at = (at + length + 3) & ~std::size_t{3};
        } else {
            EXPECT_EQ(token, 9u) << "unknown token";
            break;
        }
    }
    EXPECT_TRUE(path.empty()) << "unbalanced nodes";
    return properties;
}

std::string cells(std::initializer_list<u32> values) {
    std::string bytes;
    for (const u32 value : values) {
        for (int shift = 24; shift >= 0; shift -= 8) {
            bytes.push_back(static_cast<char>(static_cast<u8>(value >> shift)));
        }
    }
    return bytes;
}

std::string text(const char* string) {
    return std::string(string) + '\0';
}

} // namespace

TEST(Fdt, BuilderWritesAWellFormedBlob) {
    mym::FdtBuilder builder;
    builder.begin_node("");
    builder.property("flag");
    builder.property("name", "value");
    builder.begin_node("child@1");
    builder.property_cells("reg", {1, 2});
    builder.property("name", "other"); // the name string is shared
    builder.end_node();
    builder.end_node();
    const std::vector<u8> blob = builder.finish();

    const auto properties = parse(blob);
    EXPECT_EQ(properties.at(":flag"), "");
    EXPECT_EQ(properties.at(":name"), text("value"));
    EXPECT_EQ(properties.at("/child@1:reg"), cells({1, 2}));
    EXPECT_EQ(properties.at("/child@1:name"), text("other"));
    EXPECT_EQ(be32(blob, 32), sizeof("flag") + sizeof("name") + sizeof("reg"))
        << "each property name is stored once";
}

// BEH-BOOT-003: every device, the memory size, the hart count, the timer
// frequency and the ISA string.
TEST(Fdt, DescribesTheMachine) {
    const std::vector<u8> blob =
        mym::build_device_tree({.ram_size = 0x1'4000'0000, .hart_count = 1});
    const auto p = parse(blob);

    EXPECT_EQ(p.at("/memory@80000000:reg"), cells({0, 0x8000'0000, 1, 0x4000'0000}));
    EXPECT_EQ(p.at("/memory@80000000:device_type"), text("memory"));

    EXPECT_EQ(p.at("/cpus:timebase-frequency"), cells({10'000'000})); // BEH-TIME-002
    EXPECT_EQ(p.at("/cpus/cpu@0:riscv,isa"), text(mym::platform::isa_string));
    EXPECT_EQ(p.at("/cpus/cpu@0:reg"), cells({0}));
    EXPECT_EQ(p.count("/cpus/cpu@1:reg"), 0u);
    EXPECT_EQ(p.at("/cpus/cpu@0/interrupt-controller:compatible"), text("riscv,cpu-intc"));
    const std::string intc = p.at("/cpus/cpu@0/interrupt-controller:phandle");

    // BEH-MEM-001: the devices at their fixed addresses.
    EXPECT_EQ(p.at("/soc/serial@10000000:compatible"), text("ns16550a")); // BEH-DEV-030
    EXPECT_EQ(p.at("/soc/serial@10000000:reg"), cells({0, 0x1000'0000, 0, 0x100}));
    EXPECT_EQ(p.at("/soc/clint@2000000:reg"), cells({0, 0x0200'0000, 0, 0x1'0000}));
    EXPECT_EQ(p.at("/soc/clint@2000000:interrupts-extended"),
              intc + cells({3}) + intc + cells({7}));
    EXPECT_EQ(p.at("/soc/test@100000:reg"), cells({0, 0x10'0000, 0, 0x1000}));
    EXPECT_NE(p.at("/soc/test@100000:compatible").find("sifive,test1"), std::string::npos);

    // BEH-DEV-001: how stock Linux powers off and reboots.
    const std::string power = p.at("/soc/test@100000:phandle");
    EXPECT_NE(power, intc);
    EXPECT_EQ(p.at("/poweroff:regmap"), power);
    EXPECT_EQ(p.at("/poweroff:value"), cells({0x5555}));
    EXPECT_EQ(p.at("/reboot:value"), cells({0x7777}));

    EXPECT_EQ(p.at("/chosen:stdout-path"), text("/soc/serial@10000000"));
}
