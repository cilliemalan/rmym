#include "core/fdt.hpp"

#include <cstdio>

#include "core/platform.hpp"

namespace mym {

namespace {

constexpr u32 fdt_magic = 0xd00d'feed;
constexpr u32 fdt_version = 17;
constexpr u32 fdt_last_compatible_version = 16;
constexpr u32 token_begin_node = 1;
constexpr u32 token_end_node = 2;
constexpr u32 token_property = 3;
constexpr u32 token_end = 9;
constexpr std::size_t header_size = 40;
constexpr std::size_t reservation_map_size = 16; // one terminating entry

void put_be32(std::vector<u8>& out, u32 value) {
    out.push_back(static_cast<u8>(value >> 24));
    out.push_back(static_cast<u8>(value >> 16));
    out.push_back(static_cast<u8>(value >> 8));
    out.push_back(static_cast<u8>(value));
}

std::string cells_to_bytes(std::initializer_list<u32> cells) {
    std::string bytes;
    for (const u32 cell : cells) {
        for (int shift = 24; shift >= 0; shift -= 8) {
            bytes.push_back(static_cast<char>(static_cast<u8>(cell >> shift)));
        }
    }
    return bytes;
}

/// "name@address" in the form device tree node names use.
std::string unit_name(const char* name, u64 address) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%s@%llx", name,
                  static_cast<unsigned long long>(address));
    return buffer;
}

constexpr u32 high(u64 value) noexcept {
    return static_cast<u32>(value >> 32);
}
constexpr u32 low(u64 value) noexcept {
    return static_cast<u32>(value);
}

} // namespace

void FdtBuilder::append_cell(u32 value) {
    put_be32(structure_, value);
}

void FdtBuilder::append_padded(std::string_view bytes) {
    structure_.insert(structure_.end(), bytes.begin(), bytes.end());
    while (structure_.size() % 4 != 0) {
        structure_.push_back(0);
    }
}

u32 FdtBuilder::string_offset(std::string_view name) {
    // Names are stored NUL-terminated; search for one including its terminator.
    std::string key(name);
    key.push_back('\0');
    std::size_t position = strings_.find(key);
    while (position != std::string::npos && position != 0 && strings_[position - 1] != '\0') {
        position = strings_.find(key, position + 1);
    }
    if (position == std::string::npos) {
        position = strings_.size();
        strings_ += key;
    }
    return static_cast<u32>(position);
}

void FdtBuilder::property_raw(std::string_view name, std::string_view value) {
    append_cell(token_property);
    append_cell(static_cast<u32>(value.size()));
    append_cell(string_offset(name));
    append_padded(value);
}

void FdtBuilder::begin_node(std::string_view name) {
    append_cell(token_begin_node);
    std::string terminated(name);
    terminated.push_back('\0');
    append_padded(terminated);
}

void FdtBuilder::end_node() {
    append_cell(token_end_node);
}

void FdtBuilder::property(std::string_view name) {
    property_raw(name, {});
}

void FdtBuilder::property(std::string_view name, std::string_view string) {
    std::string value(string);
    value.push_back('\0');
    property_raw(name, value);
}

void FdtBuilder::property(std::string_view name, std::initializer_list<std::string_view> strings) {
    std::string value;
    for (const std::string_view string : strings) {
        value += string;
        value.push_back('\0');
    }
    property_raw(name, value);
}

void FdtBuilder::property_cells(std::string_view name, std::initializer_list<u32> cells) {
    property_raw(name, cells_to_bytes(cells));
}

std::vector<u8> FdtBuilder::finish() {
    append_cell(token_end);

    const std::size_t structure_offset = header_size + reservation_map_size;
    const std::size_t strings_offset = structure_offset + structure_.size();
    const std::size_t total_size = strings_offset + strings_.size();

    std::vector<u8> blob;
    blob.reserve(total_size);
    put_be32(blob, fdt_magic);
    put_be32(blob, static_cast<u32>(total_size));
    put_be32(blob, static_cast<u32>(structure_offset));
    put_be32(blob, static_cast<u32>(strings_offset));
    put_be32(blob, static_cast<u32>(header_size)); // memory reservation map
    put_be32(blob, fdt_version);
    put_be32(blob, fdt_last_compatible_version);
    put_be32(blob, 0); // boot CPU
    put_be32(blob, static_cast<u32>(strings_.size()));
    put_be32(blob, static_cast<u32>(structure_.size()));
    blob.insert(blob.end(), reservation_map_size, u8{0});
    blob.insert(blob.end(), structure_.begin(), structure_.end());
    blob.insert(blob.end(), strings_.begin(), strings_.end());
    return blob;
}

std::vector<u8> build_device_tree(const DeviceTreeConfig& config) {
    // Phandles: one per hart's interrupt controller, then the PLIC and the
    // power device.
    const u32 plic_phandle = config.hart_count + 1;
    const u32 power_phandle = config.hart_count + 2;
    const auto hart_phandle = [](u32 hart) { return hart + 1; };

    FdtBuilder tree;
    tree.begin_node("");
    tree.property_cells("#address-cells", {2});
    tree.property_cells("#size-cells", {2});
    tree.property("compatible", "mym,machine");
    tree.property("model", "mym");

    tree.begin_node("chosen");
    tree.property("stdout-path", "/soc/" + unit_name("serial", platform::uart_base));
    if (!config.command_line.empty()) {
        tree.property("bootargs", config.command_line);
    }
    if (config.initrd_start != config.initrd_end) {
        tree.property_cells("linux,initrd-start",
                            {high(config.initrd_start), low(config.initrd_start)});
        tree.property_cells("linux,initrd-end", {high(config.initrd_end), low(config.initrd_end)});
    }
    tree.end_node();

    tree.begin_node("cpus");
    tree.property_cells("#address-cells", {1});
    tree.property_cells("#size-cells", {0});
    tree.property_cells("timebase-frequency", {platform::timer_frequency});
    for (u32 hart = 0; hart < config.hart_count; ++hart) {
        tree.begin_node(unit_name("cpu", hart));
        tree.property("device_type", "cpu");
        tree.property_cells("reg", {hart});
        tree.property("status", "okay");
        tree.property("compatible", "riscv");
        tree.property("riscv,isa", platform::isa_string);
        tree.property("riscv,isa-base", "rv64i");
        {
            std::string extensions;
            for (const char* const extension : platform::isa_extensions) {
                extensions += extension;
                extensions.push_back('\0');
            }
            tree.property_raw("riscv,isa-extensions", extensions);
        }
        tree.property("mmu-type", "riscv,sv39");
        tree.property_cells("riscv,cbom-block-size", {platform::cache_block_size});
        tree.property_cells("riscv,cbop-block-size", {platform::cache_block_size});
        tree.property_cells("riscv,cboz-block-size", {platform::cache_block_size});
        tree.begin_node("interrupt-controller");
        tree.property_cells("#interrupt-cells", {1});
        tree.property("interrupt-controller");
        tree.property("compatible", "riscv,cpu-intc");
        tree.property_cells("phandle", {hart_phandle(hart)});
        tree.end_node();
        tree.end_node();
    }
    tree.end_node();

    tree.begin_node(unit_name("memory", platform::ram_base));
    tree.property("device_type", "memory");
    tree.property_cells("reg", {high(platform::ram_base), low(platform::ram_base),
                                high(config.ram_size), low(config.ram_size)});
    tree.end_node();

    tree.begin_node("soc");
    tree.property_cells("#address-cells", {2});
    tree.property_cells("#size-cells", {2});
    tree.property("compatible", "simple-bus");
    tree.property("ranges");

    tree.begin_node(unit_name("test", platform::power_base));
    tree.property("compatible", {"sifive,test1", "sifive,test0", "syscon"});
    tree.property_cells("reg", {high(platform::power_base), low(platform::power_base),
                                high(platform::power_size), low(platform::power_size)});
    tree.property_cells("phandle", {power_phandle});
    tree.end_node();

    tree.begin_node(unit_name("clint", platform::clint_base));
    tree.property("compatible", {"sifive,clint0", "riscv,clint0"});
    tree.property_cells("reg", {high(platform::clint_base), low(platform::clint_base),
                                high(platform::clint_size), low(platform::clint_size)});
    {
        // A software and a timer interrupt for each hart.
        std::string cells;
        for (u32 hart = 0; hart < config.hart_count; ++hart) {
            cells += cells_to_bytes({hart_phandle(hart), 3, hart_phandle(hart), 7});
        }
        tree.property_raw("interrupts-extended", cells);
    }
    tree.end_node();

    tree.begin_node(unit_name("plic", platform::plic_base));
    tree.property("compatible", {"sifive,plic-1.0.0", "riscv,plic0"});
    tree.property_cells("reg", {high(platform::plic_base), low(platform::plic_base),
                                high(platform::plic_size), low(platform::plic_size)});
    tree.property_cells("#interrupt-cells", {1});
    tree.property_cells("#address-cells", {0});
    tree.property("interrupt-controller");
    {
        // Two contexts for each hart, in order: its M-mode external
        // interrupt and its S-mode one.
        std::string cells;
        for (u32 hart = 0; hart < config.hart_count; ++hart) {
            cells += cells_to_bytes({hart_phandle(hart), 11, hart_phandle(hart), 9});
        }
        tree.property_raw("interrupts-extended", cells);
    }
    tree.property_cells("riscv,ndev", {platform::plic_sources});
    tree.property_cells("phandle", {plic_phandle});
    tree.end_node();

    tree.begin_node(unit_name("serial", platform::uart_base));
    tree.property("compatible", "ns16550a");
    tree.property_cells("reg", {high(platform::uart_base), low(platform::uart_base),
                                high(platform::uart_size), low(platform::uart_size)});
    tree.property_cells("clock-frequency", {platform::uart_clock_frequency});
    tree.property_cells("interrupt-parent", {plic_phandle});
    tree.property_cells("interrupts", {platform::uart_interrupt});
    tree.end_node();

    for (u32 slot = 0; slot < config.virtio_devices; ++slot) {
        const u64 base = platform::virtio_base + platform::virtio_slot_size * slot;
        tree.begin_node(unit_name("virtio_mmio", base));
        tree.property("compatible", "virtio,mmio");
        tree.property_cells("reg", {high(base), low(base), high(platform::virtio_slot_size),
                                    low(platform::virtio_slot_size)});
        tree.property_cells("interrupt-parent", {plic_phandle});
        tree.property_cells("interrupts", {platform::virtio_interrupt + slot});
        tree.end_node();
    }

    tree.end_node(); // soc

    tree.begin_node("poweroff");
    tree.property("compatible", "syscon-poweroff");
    tree.property_cells("regmap", {power_phandle});
    tree.property_cells("offset", {0});
    tree.property_cells("value", {0x5555});
    tree.end_node();

    tree.begin_node("reboot");
    tree.property("compatible", "syscon-reboot");
    tree.property_cells("regmap", {power_phandle});
    tree.property_cells("offset", {0});
    tree.property_cells("value", {0x7777});
    tree.end_node();

    tree.end_node(); // root
    return tree.finish();
}

} // namespace mym
