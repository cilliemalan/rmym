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
};

/// Builds the device tree describing a mym machine (BEH-BOOT-003).
std::vector<u8> build_device_tree(const DeviceTreeConfig& config);

} // namespace mym
