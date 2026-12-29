#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include "core/bits.hpp"
#include "core/bus.hpp"
#include "core/devices/clint.hpp"
#include "core/devices/power.hpp"
#include "core/devices/uart.hpp"
#include "core/hart.hpp"
#include "core/platform.hpp"

namespace mym {

/// Which tier may execute guest code. It never affects what the guest sees
/// (BEH-DET-001).
enum class TierPolicy : u32 {
    automatic = 0,
    interpreter_only = 1,
    jit_forced = 2,
};

/// What a machine is created from. Fixed for the machine's life.
struct MachineConfig {
    u32 hart_count = 1;
    u64 ram_mib = platform::default_ram_mib;
    u32 instructions_per_tick = platform::default_instructions_per_tick;
    TierPolicy tier_policy = TierPolicy::automatic;
    /// Background compilation threads; 0 derives it from the host.
    u32 jit_threads = 0;
};

/// Why a slice ended (BEH-RUN-001).
enum class StopReason : u32 {
    budget_exhausted = 0,
    idle = 1,
    breakpoint = 2,
    power_off = 3,
    reset = 4,
    stop_requested = 5,
    fatal_error = 6,
};

struct RunResult {
    StopReason reason = StopReason::budget_exhausted;
    /// The hart concerned, for a breakpoint.
    u32 hart = 0;
    /// The guest's exit code, for a power-off.
    u32 exit_code = 0;
    /// Timer ticks that passed.
    u64 ticks = 0;
};

/// Register numbers for read_register and write_register.
namespace reg {
inline constexpr u32 x0 = 0;
inline constexpr u32 f0 = 32;
inline constexpr u32 pc = 64;
} // namespace reg

/// An emulated RISC-V machine: harts, memory and devices.
///
/// Milestone 1: one hart, run on the caller's thread by the interpreter.
///
/// Operations that are refused throw Error and leave the machine unchanged.
/// Apart from request_stop, a machine is used by one thread at a time
/// (INT-C-002).
class Machine {
public:
    /// Throws Error if the configuration is out of range (invalid_argument) or
    /// asks for something this build cannot do (unsupported).
    explicit Machine(const MachineConfig& config = {});

    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;
    Machine(Machine&&) = delete;
    Machine& operator=(Machine&&) = delete;

    const MachineConfig& config() const noexcept { return config_; }

    // --- Images and reset (BEH-BOOT-001) -------------------------------------

    /// Loads an ELF executable. The first one loaded provides the entry point
    /// unless set_entry is used.
    void load_elf(std::span<const u8> file);

    /// Loads raw bytes at a guest physical address.
    void load_raw(u64 address, std::span<const u8> bytes);

    /// Overrides the entry point.
    void set_entry(u64 address);

    /// Returns the machine to its reset state with its images reloaded.
    void reset();

    /// Where in guest memory the device tree is, which is also the end of the
    /// memory images may occupy.
    u64 device_tree_address() const noexcept { return device_tree_address_; }

    // --- Running --------------------------------------------------------------

    /// Runs one slice of `ticks` timer ticks.
    RunResult run(u64 ticks);

    /// Runs `hart` for one instruction or one trap.
    RunResult step(u32 hart);

    /// Ends the current slice early, or the next one if none is running. Safe
    /// from any thread and from a signal handler (INT-RUN-002).
    void request_stop() noexcept;

    // --- Devices --------------------------------------------------------------

    void uart_write(std::span<const u8> bytes);
    std::size_t uart_read(u8* buffer, std::size_t capacity) noexcept;

    // --- Inspection (INT-DBG-001) ---------------------------------------------

    u64 read_register(u32 hart, u32 number) const;
    void write_register(u32 hart, u32 number, u64 value);
    u64 read_csr(u32 hart, u32 address);
    void write_csr(u32 hart, u32 address, u64 value);

    /// Guest RAM only: device registers are not memory.
    void read_memory(u64 address, std::span<u8> out);
    void write_memory(u64 address, std::span<const u8> bytes);

    void add_breakpoint(u32 hart, u64 address);
    void remove_breakpoint(u32 hart, u64 address);

    /// Direct access for tests and tools that link the core.
    Hart& hart(u32 index);
    Bus& bus() noexcept { return bus_; }

private:
    enum class State {
        /// No slice has run since creation or the last reset.
        fresh,
        running,
        powered_off,
        failed,
    };

    struct Image {
        u64 address = 0;
        std::vector<u8> bytes;
        /// Bytes of zero that follow `bytes` in memory.
        u64 zero_tail = 0;
    };

    void require_fresh() const;
    void require_fits(u64 address, u64 size) const;
    void require_hart(u32 hart) const;
    void place(const Image& image);
    u64 entry() const noexcept;
    RunResult advance(u64 end, bool stepping);
    StopReason run_hart(u64 end, bool stepping);
    bool is_breakpoint(u64 address) const noexcept;

    MachineConfig config_;
    Bus bus_;
    Uart uart_;
    Clint clint_;
    Power power_;
    Hart hart_;

    std::vector<u8> device_tree_;
    u64 device_tree_address_ = 0;
    std::vector<Image> images_;
    std::optional<u64> elf_entry_;
    std::optional<u64> explicit_entry_;

    State state_ = State::fresh;
    std::atomic<bool> stop_requested_{false};
    /// Sorted.
    std::vector<u64> breakpoints_;
};

} // namespace mym
