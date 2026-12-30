#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/bits.hpp"
#include "core/bus.hpp"
#include "core/devices/clint.hpp"
#include "core/devices/plic.hpp"
#include "core/devices/power.hpp"
#include "core/devices/uart.hpp"
#include "core/hart.hpp"
#include "core/platform.hpp"
#include "core/sbi.hpp"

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
    /// How many times execution arrives at an address before the region
    /// there is compiled (IMP-JIT-002); 0 is the default. Not part of the C
    /// API: it is for tests and tools, which set it low (VER-TIER-002).
    u32 jit_threshold = 0;
    /// The size of the code cache in KiB (IMP-JIT-024); 0 is the default.
    /// For tests, as above.
    u32 jit_cache_kib = 0;
};

/// Whether this build has a JIT backend for this host. Where it has none the
/// interpreter runs everything, which is a supported configuration
/// (IMP-JIT-012), and `jit_forced` is refused (INT-CFG-003).
constexpr bool has_jit() noexcept {
#if defined(MYM_JIT)
    return true;
#else
    return false;
#endif
}

/// The default of MachineConfig::jit_threshold.
inline constexpr u32 default_jit_threshold = 64;

/// Why a slice ended (BEH-RUN-001).
enum class StopReason : u32 {
    budget_exhausted = 0,
    idle = 1,
    breakpoint = 2,
    power_off = 3,
    reset = 4,
    stop_requested = 5,
    fatal_error = 6,
    trace_full = 7,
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

/// The instruction trace (INT-DBG-004). The trace is a sequence of records,
/// each a header followed by its changes, all little-endian:
///
///   header (24 bytes)                  change (24 bytes)
///   u32 size of the record in bytes    u8  kind
///   u8  kind                           u8  size in bytes of a memory change
///   u8  privilege mode before it       u16 register number or CSR address
///   u16 hart                           u32 zero
///   u64 program counter                u64 virtual address of a memory change
///   u32 instruction bits               u64 new value
///   u32 number of changes
namespace trace {
inline constexpr u8 retired = 0;
inline constexpr u8 trap = 1;
inline constexpr u8 integer_register = 0;
inline constexpr u8 float_register = 1;
inline constexpr u8 csr = 2;
inline constexpr u8 memory = 3;
inline constexpr std::size_t header_size = 24;
inline constexpr std::size_t change_size = 24;
/// No record is longer than this.
inline constexpr std::size_t max_record_size = 4096;
/// A slice ends with StopReason::trace_full once this many bytes are unread.
inline constexpr std::size_t buffer_limit = std::size_t{1} << 20;
} // namespace trace

/// An emulated RISC-V machine: harts, memory and devices.
///
/// One hart, run on the caller's thread, by the interpreter and, where the
/// tier policy and the host allow, by compiled code.
///
/// A machine boots in one of two ways. In firmware boot, which is what it
/// does unless a kernel is loaded, the images are all there is: the hart
/// starts in M-mode at their entry point. In kernel boot the machine places a
/// kernel, starts it in S-mode, and is itself the SBI the kernel calls
/// (BEH-BOOT-007).
///
/// Operations that are refused throw Error and leave the machine unchanged.
/// Apart from request_stop, a machine is used by one thread at a time
/// (INT-C-002).
class Machine {
public:
    /// Throws Error if the configuration is out of range (invalid_argument) or
    /// asks for something this build cannot do (unsupported).
    explicit Machine(const MachineConfig& config = {});
    ~Machine();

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

    /// Loads a kernel, a flat RISC-V boot image, where its header asks to be,
    /// and makes this a kernel boot. It replaces any earlier kernel, and
    /// leaves the machine in its reset state. Refused with invalid_state if
    /// the machine has an ELF image or a stated entry point, which make it a
    /// firmware boot; those are refused in turn once it has a kernel.
    void load_kernel(std::span<const u8> file);

    /// Whether a kernel is loaded.
    bool kernel_boot() const noexcept { return kernel_.has_value(); }

    /// Supplies the initrd, which the machine places below the device tree
    /// and names in it (BEH-BOOT-006). It replaces any earlier one, and an
    /// empty one means none. Like set_command_line, it leaves the machine in
    /// its reset state: the device tree changes, and may move.
    void load_initrd(std::span<const u8> bytes);

    /// Sets the command line the device tree carries (BEH-BOOT-003). It
    /// replaces any earlier one, and an empty one means none.
    void set_command_line(std::string_view text);

    /// Returns the machine to its reset state with its images reloaded.
    void reset();

    /// Where in guest memory the device tree is.
    u64 device_tree_address() const noexcept { return layout_.device_tree_address; }

    /// Where in guest memory the initrd is, if there is one.
    u64 initrd_address() const noexcept { return layout_.initrd_address; }

    /// The end of the memory images may occupy: where what the machine places
    /// itself, at the top of RAM, begins.
    u64 images_end() const noexcept { return layout_.images_end; }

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

    /// Translates a virtual address as an access of the given kind by the
    /// hart would be translated now. Throws Error(not_mapped) if the access
    /// would fault.
    u64 translate(u32 hart, u64 address, Access access);

    /// A digest of the machine's state, by which two machines are compared
    /// (VER-TIER-001): of each hart, its registers, program counter,
    /// privilege mode, CSRs, clock, retired-instruction count, reservation
    /// and timer; and, if asked, of RAM, which takes time in proportion to
    /// the RAM in use. Two machines that were given the same images and the
    /// same operations have the same digest, whatever tier ran them. Call it
    /// between slices.
    u64 digest(bool with_memory);

    /// Turns the instruction trace on or off. Records not yet read are kept.
    void set_trace(bool enabled);
    bool trace_enabled() const noexcept { return tracing_; }

    /// Moves whole trace records into `buffer`, oldest first, and returns
    /// how many bytes. Throws Error(invalid_argument) if there is a record
    /// and `capacity` is too small for it; trace::max_record_size always
    /// suffices.
    std::size_t trace_read(u8* buffer, std::size_t capacity);

    void add_breakpoint(u32 hart, u64 address);
    void remove_breakpoint(u32 hart, u64 address);

    /// Direct access for tests and tools that link the core.
    Hart& hart(u32 index);
    Bus& bus() noexcept { return bus_; }
    /// The JIT, or null if the interpreter runs everything.
    jit::Jit* jit() noexcept { return jit_.get(); }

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

    /// What the machine places at the top of RAM itself, and where
    /// (BEH-BOOT-003, BEH-BOOT-006). It follows from the configuration, the
    /// size of the initrd and the command line.
    struct Layout {
        std::vector<u8> device_tree;
        u64 device_tree_address = 0;
        u64 initrd_address = 0;
        u64 images_end = 0;
    };

    /// The kernel of a kernel boot, and the memory it occupies.
    struct Kernel {
        std::vector<u8> bytes;
        u64 address = 0;
        u64 memory_size = 0;
    };

    void require_fresh() const;
    void require_fits(u64 address, u64 size) const;
    void require_hart(u32 hart) const;
    Layout plan(u64 initrd_size, std::string_view command_line) const;
    void require_room(const Layout& layout) const;
    void place(u64 address, std::span<const u8> bytes, u64 zero_tail = 0);
    u64 entry() const noexcept;
    RunResult advance(u64 end, bool stepping);
    StopReason run_hart(u64 end, bool stepping);
    bool is_breakpoint(u64 address) const noexcept;
    void trace_begin();
    void trace_end(u8 kind);

    MachineConfig config_;
    Bus bus_;
    Uart uart_;
    Clint clint_;
    Power power_;
    Sbi sbi_;
    Hart hart_;
    Plic plic_;
    /// Null if the interpreter runs everything.
    std::unique_ptr<jit::Jit> jit_;

    Layout layout_;
    std::vector<Image> images_;
    std::optional<Kernel> kernel_;
    std::vector<u8> initrd_;
    std::string command_line_;
    std::optional<u64> elf_entry_;
    std::optional<u64> explicit_entry_;

    State state_ = State::fresh;
    std::atomic<bool> stop_requested_{false};
    /// Sorted.
    std::vector<u64> breakpoints_;

    bool tracing_ = false;
    /// Unread trace records, from trace_read_offset_ on.
    std::vector<u8> trace_;
    std::size_t trace_read_offset_ = 0;
    /// The hart's state before the step being traced.
    struct TraceSnapshot {
        u64 pc = 0;
        u32 privilege = 0;
        u32 instruction = 0;
        u64 x[32] = {};
        u64 f[32] = {};
        std::vector<u64> csrs;
    };
    TraceSnapshot trace_before_;
};

} // namespace mym
