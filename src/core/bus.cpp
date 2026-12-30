#include "core/bus.hpp"

#include <algorithm>
#include <cstring>

#include "core/error.hpp"
#include "core/platform.hpp"
#include "core/snapshot.hpp"

namespace mym {

Bus::Bus(u64 ram_size) : ram_(static_cast<std::size_t>(ram_size)), ram_size_(ram_size) {}

void Bus::map(u64 base, u64 size, Device& device) {
    const bool wraps = size == 0 || base + size < base;
    const bool hits_ram = base < platform::ram_base + ram_size_ && base + size > platform::ram_base;
    if (wraps || hits_ram) {
        throw Error(ErrorCode::invalid_argument, "device range is invalid");
    }
    for (const Mapping& other : mappings_) {
        if (base < other.base + other.size && other.base < base + size) {
            throw Error(ErrorCode::invalid_argument, "device ranges overlap");
        }
    }
    mappings_.push_back(Mapping{base, size, &device});
}

bool Bus::in_ram(u64 address, u64 length) const noexcept {
    // Written so that neither subtraction nor the comparison can wrap.
    return address >= platform::ram_base && length <= ram_size_ &&
           address - platform::ram_base <= ram_size_ - length;
}

u8* Bus::ram(u64 address, u64 length) {
    if (!in_ram(address, length)) {
        return nullptr;
    }
    const auto offset = static_cast<std::size_t>(address - platform::ram_base);
    ram_.commit(offset, static_cast<std::size_t>(length));
    return ram_.data() + offset;
}

const Bus::Mapping* Bus::find(u64 address, u64 length) const noexcept {
    for (const Mapping& mapping : mappings_) {
        if (address >= mapping.base && length <= mapping.size &&
            address - mapping.base <= mapping.size - length) {
            return &mapping;
        }
    }
    return nullptr;
}

bool Bus::read(Hart& hart, u64 address, unsigned size, u64& value) {
    if (const u8* const memory = ram(address, size)) {
        // By size, so that each is a load and not a call to copy.
        switch (size) {
        case 1:
            value = *memory;
            break;
        case 2:
            value = load_le<u16>(memory);
            break;
        case 4:
            value = load_le<u32>(memory);
            break;
        default:
            value = load_le<u64>(memory);
            break;
        }
        return true;
    }
    if (const Mapping* const mapping = find(address, size)) {
        return mapping->device->read(hart, address - mapping->base, size, value);
    }
    return false;
}

bool Bus::write(Hart& hart, u64 address, unsigned size, u64 value) {
    if (u8* const memory = ram(address, size)) {
        switch (size) {
        case 1:
            *memory = static_cast<u8>(value);
            break;
        case 2:
            store_le(memory, static_cast<u16>(value));
            break;
        case 4:
            store_le(memory, static_cast<u32>(value));
            break;
        default:
            store_le(memory, value);
            break;
        }
        return true;
    }
    if (const Mapping* const mapping = find(address, size)) {
        return mapping->device->write(hart, address - mapping->base, size, value);
    }
    return false;
}

void Bus::add_ram_to(Digest& digest) const noexcept {
    const u8* const ram = ram_.data();
    for (std::size_t offset = 0; offset < ram_.size(); offset += platform::page_size) {
        if (!ram_.committed(offset)) {
            // The rest of the chunk is as unused as this page.
            offset = (offset | (host::Memory::chunk_size - 1)) + 1 - platform::page_size;
            continue;
        }
        // A page is all zeroes if its first byte is and every byte equals the
        // one before it.
        const u8* const page = ram + offset;
        if (page[0] == 0 && std::memcmp(page, page + 1, platform::page_size - 1) == 0) {
            continue;
        }
        digest.add(offset);
        digest.add(page, platform::page_size);
    }
}

void Bus::save_ram(SnapshotWriter& out) const {
    const u8* const ram = ram_.data();
    const auto holds_something = [&](std::size_t offset) {
        const u8* const page = ram + offset;
        return page[0] != 0 || std::memcmp(page, page + 1, platform::page_size - 1) != 0;
    };
    std::size_t offset = 0;
    while (offset < ram_.size()) {
        if (!ram_.committed(offset)) {
            offset = (offset | (host::Memory::chunk_size - 1)) + 1;
            continue;
        }
        if (!holds_something(offset)) {
            offset += platform::page_size;
            continue;
        }
        // A run ends at a page of zeroes, or where the chunk does: the next
        // chunk may never have been touched.
        const std::size_t chunk_end =
            std::min(ram_.size(), (offset | (host::Memory::chunk_size - 1)) + 1);
        std::size_t end = offset + platform::page_size;
        while (end < chunk_end && holds_something(end)) {
            end += platform::page_size;
        }
        out.begin_section(snapshot::ram);
        out.quad(offset);
        out.bytes({ram + offset, end - offset});
        out.end_section();
        offset = end;
    }
}

void Bus::load_ram(SnapshotReader& in) {
    const u64 offset = in.quad();
    const std::span<const u8> bytes = in.bytes(in.remaining());
    snapshot::require(offset % platform::page_size == 0 && !bytes.empty() &&
                          bytes.size() % platform::page_size == 0 && offset <= ram_size_ &&
                          bytes.size() <= ram_size_ - offset,
                      "a run of RAM is not whole pages of it");
    u8* const memory = ram(platform::ram_base + offset, bytes.size());
    std::memcpy(memory, bytes.data(), bytes.size());
}

void Bus::reset() {
    ram_.clear();
    for (const Mapping& mapping : mappings_) {
        mapping.device->reset();
    }
}

} // namespace mym
