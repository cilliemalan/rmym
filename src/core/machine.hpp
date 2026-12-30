#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/bits.hpp"
#include "core/bus.hpp"
#include "core/devices/clint.hpp"
#include "core/devices/disk.hpp"
#include "core/devices/plic.hpp"
#include "core/devices/power.hpp"
#include "core/devices/uart.hpp"
#include "core/devices/virtio.hpp"
#include "core/hart.hpp"
#include "core/platform.hpp"
#include "core/sbi.hpp"

namespace mym {

class SnapshotReader;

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
    /// The disks, at most platform::max_disks, in the order of their slots
    /// (BEH-DEV-060).
    std::vector<DiskConfig> disks;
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
    host_error = 8,
};

struct RunResult {
    StopReason reason = StopReason::budget_exhausted;
    /// The hart concerned, where the slice ended early because of one.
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

/// The harts of a machine: a fixed number, made in place, since a hart is not
/// to be moved, and next to one another, as the devices find them.
class HartArray {
public:
    HartArray(u32 count, Bus& bus, u32 instructions_per_tick);
    ~HartArray();

    HartArray(const HartArray&) = delete;
    HartArray& operator=(const HartArray&) = delete;
    HartArray(HartArray&&) = delete;
    HartArray& operator=(HartArray&&) = delete;

    Hart& operator[](u32 index) noexcept { return harts_[index]; }
    const Hart& operator[](u32 index) const noexcept { return harts_[index]; }
    Hart* data() noexcept { return harts_; }
    u32 size() const noexcept { return count_; }
    Hart* begin() noexcept { return harts_; }
    Hart* end() noexcept { return harts_ + count_; }

private:
    Hart* harts_ = nullptr;
    u32 count_ = 0;
};

/// An emulated RISC-V machine: harts, memory and devices.
///
/// A machine with one hart runs it on the caller's thread. One with several
/// runs each on a thread of its own for the length of a slice (IMP-THR-001),
/// by the interpreter and, where the tier policy and the host allow, by
/// compiled code. The harts then run in parallel and are brought together
/// only where one needs something of another: see `bring_together`.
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
    /// asks for something this build cannot do (unsupported), if a disk
    /// file cannot be opened (host_failure), or if one is empty or not whole
    /// sectors (invalid_image).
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

    /// Writes a disk's delta into its disk file (BEH-DEV-066, INT-DISK-001).
    /// Call it between slices. Throws Error(invalid_argument) for a disk
    /// the machine does not have, Error(invalid_state) for one that is not
    /// committed or after a fatal error, and Error(host_failure), with the
    /// delta whole, if the host fails.
    void commit_disk(u32 disk);
    /// A disk, for tests and tools that link the core.
    Disk& disk(u32 index) { return *disks_.at(index); }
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
    /// the RAM in use. Two one-hart machines that were given the same images
    /// and the same operations have the same digest, whatever tier ran them,
    /// and so have two machines of several harts whose harts did nothing to
    /// one another (BEH-DET-004). Call it between slices.
    u64 digest(bool with_memory);

    /// Serialises the machine (INT-SNAP-001): its configuration, images,
    /// harts, RAM and devices, from which restore makes a machine that goes
    /// on as this one would. Nothing derived is in it, such as compiled
    /// code, and nothing that is the frontend's and not the machine's: the
    /// trace, breakpoints, a stop request. Of a disk it holds the delta
    /// and a digest of the disk file, which is read whole for it
    /// (INT-SNAP-007). Call it between slices. Throws Error(invalid_state)
    /// after a fatal error or a host error, and Error(host_failure) if a
    /// disk file cannot be read.
    std::vector<u8> snapshot();

    /// Makes a machine from a snapshot, which is untrusted: one that is
    /// malformed, or holds a state no machine could be in, is refused with
    /// Error(invalid_snapshot), and one of a format this build does not
    /// read with Error(unsupported). The snapshot says how many harts and
    /// how much RAM the machine has and what a tick is; `host` says the
    /// rest, which is the host's to choose and no part of the machine's
    /// state: the tier policy and what goes with it, and for each disk of
    /// the snapshot, in order, its file and whether it may be committed
    /// (INT-SNAP-006). Files that are not as many as the disks, or not
    /// those the snapshot was taken with, are refused with
    /// Error(disk_mismatch).
    static std::unique_ptr<Machine> restore(std::span<const u8> snapshot,
                                            const MachineConfig& host = {});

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
        /// The host failed a device (BEH-DEV-067).
        host_failed,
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

    /// How a hart's part of a slice ended. The reasons a slice can stop for
    /// (BEH-RUN-001), and two that are no reason of the hart's own.
    enum class End : u8 {
        /// It has not ended.
        none,
        budget,
        idle,
        breakpoint,
        power_off,
        reset,
        stop_requested,
        fatal,
        /// The host failed a device.
        host_error,
        trace_full,
        /// Another hart ended the slice early (IMP-THR-003).
        halted,
    };

    /// The hart's state before the step being traced.
    struct TraceSnapshot {
        u64 pc = 0;
        u32 privilege = 0;
        u32 instruction = 0;
        u64 x[32] = {};
        u64 f[32] = {};
        std::vector<u64> csrs;
    };

    /// What the machine keeps for each hart, beside the hart.
    struct Runner {
        /// Sorted.
        std::vector<u64> breakpoints;
        TraceSnapshot trace_before;
        /// The thread the hart runs on, in a machine of several.
        std::thread thread;
        End ended = End::none;

        // Under the group's mutex, in a machine of several harts.
        /// Not executing, and sure to act on whatever is posted to it before
        /// it executes again: its part of the slice is done, or it sleeps,
        /// or it waits for other harts itself.
        bool parked = true;
        /// Done with the slice.
        bool finished = true;
        /// Asleep, waiting for an interrupt (IMP-THR-005).
        bool sleeping = false;
        /// What a sleeping hart's clock is to be when it wakes of itself.
        u64 sleeps_until = 0;
        /// The clock value at which this hart must tell the sleepers that
        /// it has come that far. Read by the hart without the mutex.
        std::atomic<u64> tell_at{~u64{0}};
    };

    void load(SnapshotReader& in);
    void require_fresh() const;
    void require_fits(u64 address, u64 size) const;
    void require_hart(u32 hart) const;
    void require_runnable() const;
    Layout plan(u64 initrd_size, std::string_view command_line) const;
    void require_room(const Layout& layout) const;
    void place(u64 address, std::span<const u8> bytes, u64 zero_tail = 0);
    u64 entry() const noexcept;
    u64 time() const noexcept;
    RunResult advance(u64 end, std::optional<u32> step);
    void run_slice(u32 index, u64 end, bool stepping);
    End run_hart(u32 index, u64 end, bool stepping);
    End act_on_posted(u32 index);
    void apply_posted(Hart& hart, u32 bits);
    void settle();
    void bring_together(u32 index, u64 targets, u32 bits);
    void sync_jit(u32 index);
    bool sleep_until(u32 index, u64 target);
    bool others_have_reached(u32 index, u64 target);
    void halt_others(u32 index) noexcept;
    void start_threads();
    void hart_thread(u32 index);
    void trace_begin(u32 index);
    void trace_end(u32 index, u8 kind);

    MachineConfig config_;
    Bus bus_;
    Uart uart_;
    Power power_;
    HartArray harts_;
    /// How the harts of a machine of several reach one another. Its mutex
    /// guards the state of the slice below.
    HartGroup group_;
    Clint clint_;
    Plic plic_;
    Sbi sbi_;
    /// The virtio-mmio slots, and the disks in the first of them.
    std::vector<std::unique_ptr<VirtioMmio>> virtio_;
    std::vector<std::unique_ptr<Disk>> disks_;
    /// Set by a device the host failed, which ends the slice (BEH-DEV-067).
    std::atomic<bool> host_failed_{false};
    /// Null if the interpreter runs everything.
    std::unique_ptr<jit::Jit> jit_;
    std::unique_ptr<Runner[]> runners_;

    // The slice in progress, in a machine of several harts.
    /// Wakes the harts' threads for a slice, or to end.
    std::condition_variable slice_begins_;
    u64 slice_number_ = 0;
    u64 slice_end_ = 0;
    /// Harts that have not finished the slice.
    u32 running_ = 0;
    bool quitting_ = false;
    /// Whether the harts run together, on their threads, and so may have to
    /// wait for one another.
    bool together_ = false;
    /// Set when a hart ends the slice early: the others end it too.
    std::atomic<bool> halt_{false};

    Layout layout_;
    std::vector<Image> images_;
    std::optional<Kernel> kernel_;
    std::vector<u8> initrd_;
    std::string command_line_;
    std::optional<u64> elf_entry_;
    std::optional<u64> explicit_entry_;

    State state_ = State::fresh;
    std::atomic<bool> stop_requested_{false};

    bool tracing_ = false;
    /// Unread trace records, from trace_read_offset_ on. Harts append to
    /// them under the mutex, in the order they come to it.
    std::mutex trace_mutex_;
    std::vector<u8> trace_;
    std::size_t trace_read_offset_ = 0;
    /// How many bytes of them there are.
    std::atomic<std::size_t> trace_unread_{0};
};

} // namespace mym
