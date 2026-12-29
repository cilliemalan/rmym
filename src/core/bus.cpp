#include "core/bus.hpp"

#include "core/error.hpp"
#include "core/platform.hpp"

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
        u64 result = 0;
        std::memcpy(&result, memory, size);
        value = result;
        return true;
    }
    if (const Mapping* const mapping = find(address, size)) {
        return mapping->device->read(hart, address - mapping->base, size, value);
    }
    return false;
}

bool Bus::write(Hart& hart, u64 address, unsigned size, u64 value) {
    if (u8* const memory = ram(address, size)) {
        std::memcpy(memory, &value, size);
        return true;
    }
    if (const Mapping* const mapping = find(address, size)) {
        return mapping->device->write(hart, address - mapping->base, size, value);
    }
    return false;
}

void Bus::reset() {
    ram_.clear();
    for (const Mapping& mapping : mappings_) {
        mapping.device->reset();
    }
}

} // namespace mym
