#pragma once

#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "core/bits.hpp"

namespace mym {

/// Writes a flattened device tree (devicetree specification, version 17).
/// Nodes and properties are emitted in the order they are added; every
/// begin_node needs a matching end_node before finish.
class FdtBuilder {
public:
    void begin_node(std::string_view name);
    void end_node();

    void property(std::string_view name);
    void property(std::string_view name, std::string_view string);
    void property(std::string_view name, std::initializer_list<std::string_view> strings);
    void property_cells(std::string_view name, std::initializer_list<u32> cells);
    /// A property whose value is the given bytes exactly.
    void property_raw(std::string_view name, std::string_view bytes);

    /// Completes the tree and returns the blob.
    std::vector<u8> finish();

private:
    void append_cell(u32 value);
    void append_padded(std::string_view bytes);
    u32 string_offset(std::string_view name);

    std::vector<u8> structure_;
    std::string strings_;
};

/// What the device tree of a machine depends on.
struct DeviceTreeConfig {
    u64 ram_size = 0;
    u32 hart_count = 1;
    /// The kernel's command line, `/chosen/bootargs`. None if empty.
    std::string_view command_line;
    /// Where the initrd is in guest memory, `/chosen/linux,initrd-start` and
    /// `-end`. None if the two are equal. The size of the tree does not
    /// depend on the addresses, only on whether there is an initrd.
    u64 initrd_start = 0;
    u64 initrd_end = 0;
    /// How many of the virtio-mmio slots hold a device: the first ones. An
    /// empty slot is not described (BEH-DEV-070).
    u32 virtio_devices = 0;
};

/// Builds the device tree describing a mym machine (BEH-BOOT-003).
std::vector<u8> build_device_tree(const DeviceTreeConfig& config);

} // namespace mym
