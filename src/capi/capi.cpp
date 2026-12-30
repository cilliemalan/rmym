#include "mym/mym.h"

#include "core/error.hpp"
#include "core/machine.hpp"
#include "core/version.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <new>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

struct mym_machine {
    explicit mym_machine(const mym::MachineConfig& config)
        : owned(std::make_unique<mym::Machine>(config)), machine(*owned) {}
    explicit mym_machine(std::unique_ptr<mym::Machine> restored)
        : owned(std::move(restored)), machine(*owned) {}

    std::unique_ptr<mym::Machine> owned;
    mym::Machine& machine;
    /// The snapshot last taken, from `snapshot_taken` on: what the caller
    /// has yet to read of it (INT-DEV-001).
    std::vector<mym::u8> snapshot;
    std::size_t snapshot_taken = 0;
};

namespace {

mym_status status_of(mym::ErrorCode code) noexcept {
    switch (code) {
    case mym::ErrorCode::invalid_argument:
        return MYM_ERROR_INVALID_ARGUMENT;
    case mym::ErrorCode::invalid_state:
        return MYM_ERROR_INVALID_STATE;
    case mym::ErrorCode::unsupported:
        return MYM_ERROR_UNSUPPORTED;
    case mym::ErrorCode::invalid_image:
        return MYM_ERROR_INVALID_IMAGE;
    case mym::ErrorCode::not_mapped:
        return MYM_ERROR_NOT_MAPPED;
    case mym::ErrorCode::invalid_snapshot:
        return MYM_ERROR_INVALID_SNAPSHOT;
    case mym::ErrorCode::host_failure:
        return MYM_ERROR_HOST_FAILURE;
    case mym::ErrorCode::disk_mismatch:
        return MYM_ERROR_DISK_MISMATCH;
    }
    return MYM_ERROR_INTERNAL;
}

/// Runs `body`, turning any exception into a status. Every function that can
/// throw must go through this: exceptions may not cross the C boundary.
template <typename Body>
mym_status guarded(Body&& body) noexcept {
    try {
        body();
        return MYM_OK;
    } catch (const mym::Error& error) {
        return status_of(error.code());
    } catch (const std::bad_alloc&) {
        return MYM_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return MYM_ERROR_INTERNAL;
    }
}

std::span<const mym::u8> bytes_of(const void* data, std::size_t size) noexcept {
    return {static_cast<const mym::u8*>(data), size};
}

/// A buffer argument is acceptable if it is non-null or empty.
bool is_buffer(const void* data, std::size_t size) noexcept {
    return data != nullptr || size == 0;
}

mym_run_result to_c(const mym::RunResult& result) noexcept {
    mym_run_result converted{};
    converted.reason = static_cast<mym_stop_reason>(result.reason);
    converted.hart = result.hart;
    converted.exit_code = result.exit_code;
    converted.ticks = result.ticks;
    return converted;
}

mym_machine_config default_config() noexcept {
    const mym::MachineConfig defaults;
    mym_machine_config config{};
    config.struct_size = sizeof(mym_machine_config);
    config.hart_count = defaults.hart_count;
    config.instructions_per_tick = defaults.instructions_per_tick;
    config.ram_mib = defaults.ram_mib;
    config.tier_policy = static_cast<mym_tier_policy>(defaults.tier_policy);
    config.jit_threads = defaults.jit_threads;
    return config;
}

} // namespace

const char* mym_version(void) {
    return mym::version();
}

const char* mym_status_string(mym_status status) {
    switch (status) {
    case MYM_OK:
        return "ok";
    case MYM_ERROR_INVALID_ARGUMENT:
        return "invalid argument";
    case MYM_ERROR_OUT_OF_MEMORY:
        return "out of memory";
    case MYM_ERROR_INTERNAL:
        return "internal error";
    case MYM_ERROR_INVALID_STATE:
        return "invalid state";
    case MYM_ERROR_UNSUPPORTED:
        return "unsupported";
    case MYM_ERROR_INVALID_IMAGE:
        return "invalid image";
    case MYM_ERROR_NOT_MAPPED:
        return "address not mapped";
    case MYM_ERROR_INVALID_SNAPSHOT:
        return "invalid snapshot";
    case MYM_ERROR_HOST_FAILURE:
        return "host failure";
    case MYM_ERROR_DISK_MISMATCH:
        return "disk mismatch";
    case MYM_STATUS_MAX_ENUM:
        break;
    }
    return "unknown status";
}

void mym_machine_config_init(mym_machine_config* config) {
    if (config != nullptr) {
        *config = default_config();
    }
}

namespace {

/// The core's configuration for a caller's, or for none. False if the
/// caller's is not a configuration at all.
bool to_core(const mym_machine_config* config, mym::MachineConfig& core) {
    // INT-CFG-001: take the fields the caller knows about and default the
    // rest. A caller newer than the library may only have set the fields this
    // library knows, which is all it reads.
    mym_machine_config known = default_config();
    if (config != nullptr) {
        if (config->struct_size < sizeof(config->struct_size)) {
            return false;
        }
        const std::size_t size = std::min(config->struct_size, sizeof(mym_machine_config));
        std::copy_n(reinterpret_cast<const unsigned char*>(config), size,
                    reinterpret_cast<unsigned char*>(&known));
    }
    core.hart_count = known.hart_count;
    core.instructions_per_tick = known.instructions_per_tick;
    core.ram_mib = known.ram_mib;
    core.tier_policy = static_cast<mym::TierPolicy>(known.tier_policy);
    core.jit_threads = known.jit_threads;
    // INT-CFG-005. The count is checked before it is used as one.
    if (known.disk_count > MYM_MAX_DISKS || (known.disk_count != 0 && known.disks == nullptr)) {
        return false;
    }
    for (std::uint32_t index = 0; index < known.disk_count; ++index) {
        const mym_disk_config& disk = known.disks[index];
        if (disk.path == nullptr || (disk.flags & ~(MYM_DISK_READ_ONLY | MYM_DISK_COMMIT)) != 0) {
            return false;
        }
        mym::DiskConfig converted;
        converted.path = disk.path;
        converted.read_only = (disk.flags & MYM_DISK_READ_ONLY) != 0;
        converted.commit = (disk.flags & MYM_DISK_COMMIT) != 0;
        if (disk.write_capacity != 0) {
            converted.write_capacity = disk.write_capacity;
        }
        core.disks.push_back(std::move(converted));
    }
    return true;
}

/// The same, as a status: the conversion copies paths, and may not throw
/// across the C boundary either.
mym_status convert(const mym_machine_config* config, mym::MachineConfig& core) noexcept {
    bool converted = false;
    const mym_status status = guarded([&] { converted = to_core(config, core); });
    return status != MYM_OK ? status : converted ? MYM_OK : MYM_ERROR_INVALID_ARGUMENT;
}

} // namespace

mym_status mym_machine_create(const mym_machine_config* config, mym_machine** out) {
    if (out == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    mym::MachineConfig core;
    if (const mym_status status = convert(config, core); status != MYM_OK) {
        return status;
    }
    return guarded([&] { *out = new mym_machine(core); });
}

void mym_machine_destroy(mym_machine* machine) {
    delete machine;
}

mym_status mym_machine_load_elf(mym_machine* machine, const void* data, size_t size) {
    if (machine == nullptr || data == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.load_elf(bytes_of(data, size)); });
}

mym_status mym_machine_load_raw(mym_machine* machine, uint64_t address, const void* data,
                                size_t size) {
    if (machine == nullptr || !is_buffer(data, size)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.load_raw(address, bytes_of(data, size)); });
}

mym_status mym_machine_set_entry(mym_machine* machine, uint64_t address) {
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.set_entry(address); });
}

mym_status mym_machine_load_kernel(mym_machine* machine, const void* data, size_t size) {
    if (machine == nullptr || !is_buffer(data, size)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.load_kernel(bytes_of(data, size)); });
}

mym_status mym_machine_load_initrd(mym_machine* machine, const void* data, size_t size) {
    if (machine == nullptr || !is_buffer(data, size)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.load_initrd(bytes_of(data, size)); });
}

mym_status mym_machine_set_command_line(mym_machine* machine, const char* text) {
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] {
        machine->machine.set_command_line(text != nullptr ? std::string_view(text)
                                                          : std::string_view());
    });
}

mym_status mym_machine_reset(mym_machine* machine) {
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.reset(); });
}

mym_status mym_machine_run(mym_machine* machine, uint64_t ticks, mym_run_result* result) {
    if (result != nullptr) {
        *result = mym_run_result{};
    }
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] {
        const mym::RunResult ran = machine->machine.run(ticks);
        if (result != nullptr) {
            *result = to_c(ran);
        }
    });
}

void mym_machine_request_stop(mym_machine* machine) {
    if (machine != nullptr) {
        machine->machine.request_stop();
    }
}

mym_status mym_machine_disk_commit(mym_machine* machine, uint32_t disk) {
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.commit_disk(disk); });
}

mym_status mym_machine_uart_write(mym_machine* machine, const void* data, size_t size) {
    if (machine == nullptr || !is_buffer(data, size)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.uart_write(bytes_of(data, size)); });
}

mym_status mym_machine_uart_read(mym_machine* machine, void* buffer, size_t capacity,
                                 size_t* size) {
    if (size != nullptr) {
        *size = 0;
    }
    if (machine == nullptr || size == nullptr || !is_buffer(buffer, capacity)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded(
        [&] { *size = machine->machine.uart_read(static_cast<mym::u8*>(buffer), capacity); });
}

mym_status mym_machine_read_register(mym_machine* machine, uint32_t hart, uint32_t number,
                                     uint64_t* value) {
    if (value != nullptr) {
        *value = 0;
    }
    if (machine == nullptr || value == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { *value = machine->machine.read_register(hart, number); });
}

mym_status mym_machine_write_register(mym_machine* machine, uint32_t hart, uint32_t number,
                                      uint64_t value) {
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.write_register(hart, number, value); });
}

mym_status mym_machine_read_csr(mym_machine* machine, uint32_t hart, uint32_t address,
                                uint64_t* value) {
    if (value != nullptr) {
        *value = 0;
    }
    if (machine == nullptr || value == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { *value = machine->machine.read_csr(hart, address); });
}

mym_status mym_machine_write_csr(mym_machine* machine, uint32_t hart, uint32_t address,
                                 uint64_t value) {
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.write_csr(hart, address, value); });
}

mym_status mym_machine_read_memory(mym_machine* machine, uint64_t address, void* buffer,
                                   size_t size) {
    if (machine == nullptr || !is_buffer(buffer, size)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    const mym_status status = guarded(
        [&] { machine->machine.read_memory(address, {static_cast<mym::u8*>(buffer), size}); });
    if (status != MYM_OK) {
        std::fill_n(static_cast<mym::u8*>(buffer), size, mym::u8{0});
    }
    return status;
}

mym_status mym_machine_write_memory(mym_machine* machine, uint64_t address, const void* data,
                                    size_t size) {
    if (machine == nullptr || !is_buffer(data, size)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.write_memory(address, bytes_of(data, size)); });
}

mym_status mym_machine_add_breakpoint(mym_machine* machine, uint32_t hart, uint64_t address) {
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.add_breakpoint(hart, address); });
}

mym_status mym_machine_remove_breakpoint(mym_machine* machine, uint32_t hart, uint64_t address) {
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.remove_breakpoint(hart, address); });
}

mym_status mym_machine_step(mym_machine* machine, uint32_t hart, mym_run_result* result) {
    if (result != nullptr) {
        *result = mym_run_result{};
    }
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] {
        const mym::RunResult ran = machine->machine.step(hart);
        if (result != nullptr) {
            *result = to_c(ran);
        }
    });
}

mym_status mym_machine_translate(mym_machine* machine, uint32_t hart, uint64_t address,
                                 mym_access access, uint64_t* physical) {
    if (physical != nullptr) {
        *physical = 0;
    }
    if (machine == nullptr || physical == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    mym::Access kind = mym::Access::read;
    switch (access) {
    case MYM_ACCESS_READ:
        break;
    case MYM_ACCESS_WRITE:
        kind = mym::Access::write;
        break;
    case MYM_ACCESS_EXECUTE:
        kind = mym::Access::execute;
        break;
    default:
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { *physical = machine->machine.translate(hart, address, kind); });
}

mym_status mym_machine_set_trace(mym_machine* machine, int enabled) {
    if (machine == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] { machine->machine.set_trace(enabled != 0); });
}

mym_status mym_machine_trace_read(mym_machine* machine, void* buffer, size_t capacity,
                                  size_t* size) {
    if (size != nullptr) {
        *size = 0;
    }
    if (machine == nullptr || size == nullptr || !is_buffer(buffer, capacity)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded(
        [&] { *size = machine->machine.trace_read(static_cast<mym::u8*>(buffer), capacity); });
}

mym_status mym_machine_snapshot(mym_machine* machine, uint64_t* size) {
    if (size != nullptr) {
        *size = 0;
    }
    if (machine == nullptr || size == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    return guarded([&] {
        std::vector<mym::u8> taken = machine->machine.snapshot();
        machine->snapshot = std::move(taken);
        machine->snapshot_taken = 0;
        *size = machine->snapshot.size();
    });
}

mym_status mym_machine_snapshot_read(mym_machine* machine, void* buffer, size_t capacity,
                                     size_t* size) {
    if (size != nullptr) {
        *size = 0;
    }
    if (machine == nullptr || size == nullptr || !is_buffer(buffer, capacity)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    const std::size_t count =
        std::min(capacity, machine->snapshot.size() - machine->snapshot_taken);
    if (count != 0) {
        std::copy_n(machine->snapshot.data() + machine->snapshot_taken, count,
                    static_cast<mym::u8*>(buffer));
    }
    machine->snapshot_taken += count;
    if (machine->snapshot_taken == machine->snapshot.size()) {
        // All read: the machine no longer holds it.
        std::vector<mym::u8>().swap(machine->snapshot);
        machine->snapshot_taken = 0;
    }
    *size = count;
    return MYM_OK;
}

mym_status mym_machine_restore(const mym_machine_config* config, const void* snapshot, size_t size,
                               mym_machine** out) {
    if (out == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    mym::MachineConfig core;
    if (snapshot == nullptr) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    if (const mym_status status = convert(config, core); status != MYM_OK) {
        return status;
    }
    return guarded(
        [&] { *out = new mym_machine(mym::Machine::restore(bytes_of(snapshot, size), core)); });
}

// The constants of mym.h that restate the core's.
static_assert(MYM_TRACE_HEADER_SIZE == mym::trace::header_size);
static_assert(MYM_TRACE_CHANGE_SIZE == mym::trace::change_size);
static_assert(MYM_TRACE_RECORD_MAX == mym::trace::max_record_size);
static_assert(MYM_TRACE_BUFFER_LIMIT == mym::trace::buffer_limit);
static_assert(MYM_TRACE_TRAP == mym::trace::trap && MYM_TRACE_CHANGE_MEMORY == mym::trace::memory);
static_assert(MYM_TRACE_CHANGE_F == mym::trace::float_register &&
              MYM_TRACE_CHANGE_CSR == mym::trace::csr);
static_assert(static_cast<unsigned>(MYM_STOP_TRACE_FULL) ==
              static_cast<unsigned>(mym::StopReason::trace_full));
static_assert(MYM_MAX_DISKS == mym::platform::max_disks);
static_assert(static_cast<unsigned>(MYM_STOP_HOST_ERROR) ==
              static_cast<unsigned>(mym::StopReason::host_error));
static_assert(static_cast<unsigned>(MYM_ACCESS_EXECUTE) ==
              static_cast<unsigned>(mym::Access::execute));
