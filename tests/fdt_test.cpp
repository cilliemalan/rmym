// The device tree a machine hands to its guest (BEH-BOOT-003).

#include "core/fdt.hpp"
#include "core/platform.hpp"
#include "device_tree.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

using mym::u32;
using mym::u8;
using mymtest::fdt::be32;
using mymtest::fdt::cells;
using mymtest::fdt::parse;
using mymtest::fdt::text;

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
    mym::DeviceTreeConfig config;
    config.ram_size = 0x1'4000'0000;
    const std::vector<u8> blob = mym::build_device_tree(config);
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

    // BEH-ISA-002, BEH-ISA-003: what an operating system needs to know of
    // the hart.
    EXPECT_EQ(p.at("/cpus/cpu@0:mmu-type"), text("riscv,sv39"));
    const std::string& extensions = p.at("/cpus/cpu@0:riscv,isa-extensions");
    for (const char* const extension : {"i", "c", "zicboz", "zfa", "zknh", "sstc", "svade"}) {
        EXPECT_NE(('\0' + extensions).find('\0' + text(extension)), std::string::npos) << extension;
    }
    EXPECT_NE(std::string(mym::platform::isa_string).find("_zcb_"), std::string::npos);
    EXPECT_EQ(p.at("/cpus/cpu@0:riscv,cboz-block-size"), cells({64}));
    EXPECT_EQ(p.at("/cpus/cpu@0:riscv,cbom-block-size"), cells({64}));

    // BEH-DEV-020: the PLIC, with an M-mode and an S-mode context per hart,
    // and the UART's interrupt routed through it.
    EXPECT_NE(p.at("/soc/plic@c000000:compatible").find("sifive,plic-1.0.0"), std::string::npos);
    EXPECT_EQ(p.at("/soc/plic@c000000:reg"), cells({0, 0x0c00'0000, 0, 0x60'0000}));
    EXPECT_EQ(p.at("/soc/plic@c000000:interrupts-extended"),
              intc + cells({11}) + intc + cells({9}));
    EXPECT_EQ(p.at("/soc/plic@c000000:riscv,ndev"), cells({31}));
    EXPECT_EQ(p.count("/soc/plic@c000000:interrupt-controller"), 1u);
    const std::string plic = p.at("/soc/plic@c000000:phandle");
    EXPECT_NE(plic, intc);
    EXPECT_NE(plic, power);
    EXPECT_EQ(p.at("/soc/serial@10000000:interrupt-parent"), plic);
    EXPECT_EQ(p.at("/soc/serial@10000000:interrupts"), cells({10}));
}

// BEH-BOOT-003: the command line and the initrd's place, only when there are
// any. The addresses do not change the size of the tree, which is what lets
// the machine choose them after it knows that size.
TEST(Fdt, CarriesTheCommandLineAndTheInitrd) {
    mym::DeviceTreeConfig config;
    config.ram_size = 0x1000'0000;
    const std::vector<u8> plain = mym::build_device_tree(config);
    const auto without = parse(plain);
    EXPECT_EQ(without.count("/chosen:bootargs"), 0u);
    EXPECT_EQ(without.count("/chosen:linux,initrd-start"), 0u);
    EXPECT_EQ(without.count("/chosen:linux,initrd-end"), 0u);

    config.command_line = "console=ttyS0 quiet";
    config.initrd_start = 0x1'8f00'0000;
    config.initrd_end = 0x1'8f00'1234;
    const std::vector<u8> full = mym::build_device_tree(config);
    const auto with = parse(full);
    EXPECT_EQ(with.at("/chosen:bootargs"), text("console=ttyS0 quiet"));
    EXPECT_EQ(with.at("/chosen:linux,initrd-start"), cells({1, 0x8f00'0000}));
    EXPECT_EQ(with.at("/chosen:linux,initrd-end"), cells({1, 0x8f00'1234}));
    EXPECT_EQ(with.at("/chosen:stdout-path"), text("/soc/serial@10000000"));

    config.initrd_start = 0;
    config.initrd_end = 1;
    EXPECT_EQ(mym::build_device_tree(config).size(), full.size());
}
