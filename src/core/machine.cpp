#include "core/machine.hpp"

#include <algorithm>
#include <limits>

#include "core/elf.hpp"
#include "core/error.hpp"
#include "core/fdt.hpp"

namespace mym {

namespace {

constexpr u32 max_harts = 64;

/// Checks a configuration and returns it (INT-CFG-002).
MachineConfig validated(const MachineConfig& config) {
    if (config.hart_count == 0 || config.hart_count > max_harts) {
        throw Error(ErrorCode::invalid_argument, "hart count is out of range");
    }
    if (config.ram_mib < platform::min_ram_mib || config.ram_mib > platform::max_ram_mib) {
        throw Error(ErrorCode::invalid_argument, "RAM size is out of range");
    }
    if (config.instructions_per_tick == 0) {
        throw Error(ErrorCode::invalid_argument, "instructions per tick must not be zero");
    }
    switch (config.tier_policy) {
    case TierPolicy::automatic:
    case TierPolicy::interpreter_only:
        break;
    case TierPolicy::jit_forced:
        // INT-CFG-003: no JIT backend exists on any host yet.
        throw Error(ErrorCode::unsupported, "this build has no JIT");
    default:
        throw Error(ErrorCode::invalid_argument, "unknown tier policy");
    }
    if (config.hart_count != 1) {
        throw Error(ErrorCode::unsupported, "only one hart is supported so far");
    }
    return config;
}

constexpr u64 never = std::numeric_limits<u64>::max();

} // namespace

Machine::Machine(const MachineConfig& config)
    : config_(validated(config)), bus_(config.ram_mib * platform::mib),
      hart_(0, bus_, config.instructions_per_tick) {
    bus_.map(platform::power_base, platform::power_size, power_);
    bus_.map(platform::clint_base, platform::clint_size, clint_);
    bus_.map(platform::uart_base, platform::uart_size, uart_);

    device_tree_ = build_device_tree(DeviceTreeConfig{bus_.ram_size(), config_.hart_count});
    // The device tree sits in the last pages of RAM.
    const u64 reserved =
        (device_tree_.size() + platform::page_size - 1) & ~(platform::page_size - 1);
    device_tree_address_ = platform::ram_base + bus_.ram_size() - reserved;

    reset();
}

// --- Images and reset ---------------------------------------------------------

void Machine::require_fresh() const {
    if (state_ != State::fresh) {
        throw Error(ErrorCode::invalid_state, "the machine has already run");
    }
}

void Machine::require_fits(u64 address, u64 size) const {
    // Images may use RAM below the device tree.
    const u64 available = device_tree_address_ - platform::ram_base;
    if (address < platform::ram_base || size > available ||
        address - platform::ram_base > available - size) {
        throw Error(ErrorCode::invalid_image, "the image does not fit in RAM");
    }
}

void Machine::require_hart(u32 hart) const {
    if (hart >= config_.hart_count) {
        throw Error(ErrorCode::invalid_argument, "no such hart");
    }
}

void Machine::place(const Image& image) {
    const u64 size = image.bytes.size() + image.zero_tail;
    u8* const memory = bus_.ram(image.address, size);
    if (memory == nullptr) {
        throw Error(ErrorCode::invalid_image, "the image does not fit in RAM");
    }
    std::copy(image.bytes.begin(), image.bytes.end(), memory);
    std::fill_n(memory + image.bytes.size(), image.zero_tail, u8{0});
}

u64 Machine::entry() const noexcept {
    if (explicit_entry_) {
        return *explicit_entry_;
    }
    return elf_entry_.value_or(platform::ram_base);
}

void Machine::load_elf(std::span<const u8> file) {
    require_fresh();
    const ElfImage elf = parse_elf(file);
    // Check everything before changing anything (INT-OP-002).
    std::vector<Image> loaded;
    loaded.reserve(elf.segments.size());
    for (const ElfSegment& segment : elf.segments) {
        require_fits(segment.address, segment.memory_size);
        loaded.push_back(Image{segment.address,
                               std::vector<u8>(segment.data.begin(), segment.data.end()),
                               segment.memory_size - segment.data.size()});
    }
    images_.reserve(images_.size() + loaded.size());
    for (Image& image : loaded) {
        place(image);
        images_.push_back(std::move(image));
    }
    if (!elf_entry_) {
        elf_entry_ = elf.entry;
    }
    hart_.pc = entry();
}

void Machine::load_raw(u64 address, std::span<const u8> bytes) {
    require_fresh();
    require_fits(address, bytes.size());
    Image image{address, std::vector<u8>(bytes.begin(), bytes.end()), 0};
    images_.reserve(images_.size() + 1);
    place(image);
    images_.push_back(std::move(image));
}

void Machine::set_entry(u64 address) {
    require_fresh();
    explicit_entry_ = address;
    hart_.pc = entry();
}

void Machine::reset() {
    bus_.reset();
    for (const Image& image : images_) {
        place(image);
    }
    place(Image{device_tree_address_, device_tree_, 0});
    hart_.reset(entry(), device_tree_address_);
    state_ = State::fresh;
}

// --- Running --------------------------------------------------------------------

void Machine::request_stop() noexcept {
    // Order matters: see the matching sequence in run_hart.
    stop_requested_.store(true, std::memory_order_seq_cst);
    hart_.stop_at.store(0, std::memory_order_seq_cst);
}

bool Machine::is_breakpoint(u64 address) const noexcept {
    return std::binary_search(breakpoints_.begin(), breakpoints_.end(), address);
}

StopReason Machine::run_hart(u64 end, bool stepping) {
    Hart& hart = hart_;
    const bool watch_breakpoints = !stepping && !breakpoints_.empty();
    // A slice that starts on a breakpoint must get past it.
    bool made_progress = false;

    for (;;) {
        switch (power_.request()) {
        case PowerRequest::power_off:
            return StopReason::power_off;
        case PowerRequest::reset:
            return StopReason::reset;
        case PowerRequest::none:
            break;
        }
        if (hart.clock >= end) {
            return StopReason::budget_exhausted;
        }

        const u64 ready = hart.pending_interrupts() & hart.mie;
        if (hart.waiting) {
            if (ready != 0) {
                hart.waiting = false;
            } else {
                // BEH-TIME-005: time jumps to the timer deadline or the end
                // of the slice, whichever is first.
                const u64 deadline = hart.timer_deadline();
                const bool timer_armed = (hart.mie & interrupt::mti) != 0 && deadline != never;
                if (timer_armed && deadline < end) {
                    hart.skip_to(deadline);
                    continue;
                }
                hart.skip_to(end);
                return timer_armed ? StopReason::budget_exhausted : StopReason::idle;
            }
        }
        if (ready != 0 && (hart.mstatus & mstatus::mie) != 0) {
            hart.take_interrupt(ready);
            made_progress = true;
            continue;
        }

        if (watch_breakpoints && made_progress && is_breakpoint(hart.pc)) {
            return StopReason::breakpoint;
        }
        made_progress = true;

        if (hart.landing_pad_expected && !hart.check_landing_pad()) {
            continue; // trapped instead
        }

        // Run until the slice ends or the timer interrupt becomes pending,
        // or for one instruction while breakpoints need checking.
        u64 burst_end = end;
        const u64 deadline = hart.timer_deadline();
        if (deadline > hart.clock) {
            burst_end = std::min(burst_end, deadline);
        }
        if (watch_breakpoints) {
            burst_end = std::min(burst_end, hart.clock + 1);
        }

        // request_stop stores its flag and then zeroes stop_at. Storing
        // stop_at here and then loading the flag means one of the two always
        // sees the other, so a request is never lost.
        hart.stop_at.store(burst_end, std::memory_order_seq_cst);
        if (stop_requested_.load(std::memory_order_seq_cst)) {
            stop_requested_.store(false, std::memory_order_seq_cst);
            return StopReason::stop_requested;
        }
        hart.run();
    }
}

RunResult Machine::advance(u64 end, bool stepping) {
    RunResult result;
    const u64 start_tick = hart_.mtime();
    state_ = State::running;

    hart_.enter_host_fp();
    try {
        result.reason = run_hart(end, stepping);
    } catch (...) {
        // BEH-RUN-001: the machine cannot continue.
        hart_.leave_host_fp();
        state_ = State::failed;
        result.reason = StopReason::fatal_error;
        return result;
    }
    hart_.leave_host_fp();
    result.ticks = hart_.mtime() - start_tick;

    switch (result.reason) {
    case StopReason::power_off:
        result.exit_code = power_.exit_code();
        state_ = State::powered_off;
        break;
    case StopReason::reset:
        reset(); // BEH-RUN-003
        break;
    case StopReason::budget_exhausted:
        if (stepping) {
            result.reason = StopReason::breakpoint;
        }
        break;
    default:
        break;
    }
    return result;
}

RunResult Machine::run(u64 ticks) {
    if (state_ == State::powered_off || state_ == State::failed) {
        throw Error(ErrorCode::invalid_state, "the machine has stopped for good");
    }
    const u64 per_tick = config_.instructions_per_tick;
    if (ticks > (never - hart_.clock) / per_tick) {
        throw Error(ErrorCode::invalid_argument, "the slice is too long");
    }
    return advance(hart_.clock + ticks * per_tick, false);
}

RunResult Machine::step(u32 hart) {
    require_hart(hart);
    if (state_ == State::powered_off || state_ == State::failed) {
        throw Error(ErrorCode::invalid_state, "the machine has stopped for good");
    }
    if (hart_.clock == never) {
        throw Error(ErrorCode::invalid_state, "guest time is exhausted");
    }
    return advance(hart_.clock + 1, true);
}

// --- Devices --------------------------------------------------------------------

void Machine::uart_write(std::span<const u8> bytes) {
    uart_.supply(bytes.data(), bytes.size());
}

std::size_t Machine::uart_read(u8* buffer, std::size_t capacity) noexcept {
    return uart_.take(buffer, capacity);
}

// --- Inspection -----------------------------------------------------------------

Hart& Machine::hart(u32 index) {
    require_hart(index);
    return hart_;
}

u64 Machine::read_register(u32 hart, u32 number) const {
    require_hart(hart);
    if (number < reg::f0) {
        return hart_.x[number];
    }
    if (number < reg::pc) {
        return hart_.f[number - reg::f0];
    }
    if (number == reg::pc) {
        return hart_.pc;
    }
    throw Error(ErrorCode::invalid_argument, "no such register");
}

void Machine::write_register(u32 hart, u32 number, u64 value) {
    require_hart(hart);
    if (number < reg::f0) {
        if (number != 0) {
            hart_.x[number] = value;
        }
    } else if (number < reg::pc) {
        hart_.f[number - reg::f0] = value;
    } else if (number == reg::pc) {
        hart_.pc = value & ~u64{1}; // instructions are 16-bit aligned
    } else {
        throw Error(ErrorCode::invalid_argument, "no such register");
    }
}

u64 Machine::read_csr(u32 hart, u32 address) {
    require_hart(hart);
    u64 value = 0;
    if (address > 0xfff || !hart_.csr_read(address, value)) {
        throw Error(ErrorCode::invalid_argument, "the CSR cannot be read");
    }
    return value;
}

void Machine::write_csr(u32 hart, u32 address, u64 value) {
    require_hart(hart);
    if (address > 0xfff || !hart_.csr_write(address, value, false)) {
        throw Error(ErrorCode::invalid_argument, "the CSR cannot be written");
    }
}

void Machine::read_memory(u64 address, std::span<u8> out) {
    const u8* const memory = bus_.ram(address, out.size());
    if (memory == nullptr) {
        throw Error(ErrorCode::invalid_argument, "the range is not in RAM");
    }
    std::copy_n(memory, out.size(), out.data());
}

void Machine::write_memory(u64 address, std::span<const u8> bytes) {
    u8* const memory = bus_.ram(address, bytes.size());
    if (memory == nullptr) {
        throw Error(ErrorCode::invalid_argument, "the range is not in RAM");
    }
    std::copy(bytes.begin(), bytes.end(), memory);
}

void Machine::add_breakpoint(u32 hart, u64 address) {
    require_hart(hart);
    const auto position = std::lower_bound(breakpoints_.begin(), breakpoints_.end(), address);
    if (position == breakpoints_.end() || *position != address) {
        breakpoints_.insert(position, address);
    }
}

void Machine::remove_breakpoint(u32 hart, u64 address) {
    require_hart(hart);
    const auto position = std::lower_bound(breakpoints_.begin(), breakpoints_.end(), address);
    if (position == breakpoints_.end() || *position != address) {
        throw Error(ErrorCode::invalid_argument, "no such breakpoint");
    }
    breakpoints_.erase(position);
}

} // namespace mym
