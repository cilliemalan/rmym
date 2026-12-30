#include "core/machine.hpp"

#include <algorithm>
#include <limits>

#include "core/elf.hpp"
#include "core/error.hpp"
#include "core/fdt.hpp"
#include "core/jit/jit.hpp"
#include "core/kernel.hpp"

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
        if (!has_jit()) { // INT-CFG-003
            throw Error(ErrorCode::unsupported, "this build has no JIT");
        }
        break;
    default:
        throw Error(ErrorCode::invalid_argument, "unknown tier policy");
    }
    if (config.hart_count != 1) {
        throw Error(ErrorCode::unsupported, "only one hart is supported so far");
    }
    return config;
}

constexpr u64 never = std::numeric_limits<u64>::max();

/// The longest command line. Far beyond what a kernel accepts, and small
/// enough that the device tree's 32-bit sizes are in no danger.
constexpr std::size_t max_command_line = 65536;

constexpr u64 page_floor(u64 address) noexcept {
    return address & ~(platform::page_size - 1);
}

/// Whether two ranges of memory share a byte. Neither wraps.
constexpr bool overlap(u64 first, u64 first_size, u64 second, u64 second_size) noexcept {
    return first < second + second_size && second < first + first_size;
}

/// The CSRs whose changes the trace reports: those that hold state of their
/// own. Views of another CSR (sstatus, sie, sip, fcsr) and the counters,
/// which change with every instruction, are left out.
constexpr u32 traced_csrs[] = {
    csr::fflags,        csr::frm,           csr::mstatus,       csr::medeleg,
    csr::mideleg,       csr::mie,           csr::mtvec,         csr::mcounteren,
    csr::menvcfg,       csr::mscratch,      csr::mepc,          csr::mcause,
    csr::mtval,         csr::mip,           csr::mseccfg,       csr::pmpcfg0,
    csr::pmpcfg2,       csr::pmpaddr0,      csr::pmpaddr0 + 1,  csr::pmpaddr0 + 2,
    csr::pmpaddr0 + 3,  csr::pmpaddr0 + 4,  csr::pmpaddr0 + 5,  csr::pmpaddr0 + 6,
    csr::pmpaddr0 + 7,  csr::pmpaddr0 + 8,  csr::pmpaddr0 + 9,  csr::pmpaddr0 + 10,
    csr::pmpaddr0 + 11, csr::pmpaddr0 + 12, csr::pmpaddr0 + 13, csr::pmpaddr0 + 14,
    csr::pmpaddr15,     csr::stvec,         csr::scounteren,    csr::senvcfg,
    csr::sscratch,      csr::sepc,          csr::scause,        csr::stval,
    csr::satp,          csr::stimecmp,
};

/// Appends one change to a trace record.
void append_change(std::vector<u8>& out, u8 kind, unsigned size, u32 number, u64 address,
                   u64 value) {
    u8 bytes[trace::change_size] = {};
    bytes[0] = kind;
    bytes[1] = static_cast<u8>(size);
    store_le(bytes + 2, static_cast<u16>(number));
    store_le(bytes + 8, address);
    store_le(bytes + 16, value);
    out.insert(out.end(), bytes, bytes + sizeof(bytes));
}

} // namespace

Machine::Machine(const MachineConfig& config)
    : config_(validated(config)), bus_(config.ram_mib * platform::mib), sbi_(bus_, uart_, power_),
      hart_(0, bus_, config.instructions_per_tick), plic_(&hart_, 1) {
    bus_.map(platform::power_base, platform::power_size, power_);
    bus_.map(platform::clint_base, platform::clint_size, clint_);
    bus_.map(platform::plic_base, platform::plic_size, plic_);
    bus_.map(platform::uart_base, platform::uart_size, uart_);
    uart_.connect(plic_, platform::uart_interrupt);

    layout_ = plan(0, {});

    if (has_jit() && config_.tier_policy != TierPolicy::interpreter_only) {
        jit::Options options;
        options.forced = config_.tier_policy == TierPolicy::jit_forced;
        options.threads = config_.jit_threads;
        options.cache_size = std::size_t{config_.jit_cache_kib} << 10;
        options.ram_size = bus_.ram_size();
        jit_ = std::make_unique<jit::Jit>(options, &Hart::interpret_for_compiled,
                                          &Hart::compute_fp_for_compiled);
        hart_.attach_jit(jit_.get(), config_.jit_threshold != 0 ? config_.jit_threshold
                                                                : default_jit_threshold);
    }

    reset();
}

Machine::~Machine() = default;

// --- Images and reset ---------------------------------------------------------

void Machine::require_fresh() const {
    if (state_ != State::fresh) {
        throw Error(ErrorCode::invalid_state, "the machine has already run");
    }
}

void Machine::require_fits(u64 address, u64 size) const {
    // Images may use RAM below what the machine places itself.
    const u64 available = layout_.images_end - platform::ram_base;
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

/// Works out where the device tree and an initrd of the given size go: the
/// tree in the last pages of RAM, the initrd in the pages directly below it.
/// Throws Error(invalid_image) if RAM is too small for them. Changes nothing.
Machine::Layout Machine::plan(u64 initrd_size, std::string_view command_line) const {
    const u64 ram_size = bus_.ram_size();
    DeviceTreeConfig tree;
    tree.ram_size = ram_size;
    tree.hart_count = config_.hart_count;
    tree.command_line = command_line;
    // Any two addresses that differ: the tree is the same size whatever they
    // are.
    tree.initrd_end = initrd_size != 0 ? 1 : 0;
    Layout layout;
    layout.device_tree = build_device_tree(tree);
    const u64 tree_size = layout.device_tree.size();
    if (tree_size > ram_size - (platform::page_size - 1)) {
        throw Error(ErrorCode::invalid_image, "the device tree does not fit in RAM");
    }
    layout.device_tree_address = page_floor(platform::ram_base + ram_size - tree_size);
    layout.images_end = layout.device_tree_address;
    if (initrd_size != 0) {
        if (initrd_size > layout.device_tree_address - platform::ram_base) {
            throw Error(ErrorCode::invalid_image, "the initrd does not fit in RAM");
        }
        layout.initrd_address = page_floor(layout.device_tree_address - initrd_size);
        tree.initrd_start = layout.initrd_address;
        tree.initrd_end = layout.initrd_address + initrd_size;
        layout.device_tree = build_device_tree(tree);
        layout.images_end = layout.initrd_address;
    }
    return layout;
}

/// Throws Error(invalid_image) unless every image already loaded lies below
/// what `layout` places.
void Machine::require_room(const Layout& layout) const {
    for (const Image& image : images_) {
        if (image.address + image.bytes.size() + image.zero_tail > layout.images_end) {
            throw Error(ErrorCode::invalid_image, "it would overlap an image already loaded");
        }
    }
    if (kernel_ && kernel_->address + kernel_->memory_size > layout.images_end) {
        throw Error(ErrorCode::invalid_image, "it would overlap the kernel");
    }
}

void Machine::place(u64 address, std::span<const u8> bytes, u64 zero_tail) {
    u8* const memory = bus_.ram(address, bytes.size() + zero_tail);
    if (memory == nullptr) {
        throw Error(ErrorCode::invalid_image, "the image does not fit in RAM");
    }
    std::copy(bytes.begin(), bytes.end(), memory);
    std::fill_n(memory + bytes.size(), zero_tail, u8{0});
}

u64 Machine::entry() const noexcept {
    if (kernel_) {
        return kernel_->address;
    }
    if (explicit_entry_) {
        return *explicit_entry_;
    }
    return elf_entry_.value_or(platform::ram_base);
}

void Machine::load_elf(std::span<const u8> file) {
    require_fresh();
    if (kernel_) {
        throw Error(ErrorCode::invalid_state, "the machine boots a kernel");
    }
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
        place(image.address, image.bytes, image.zero_tail);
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
    if (kernel_ && overlap(address, bytes.size(), kernel_->address, kernel_->memory_size)) {
        throw Error(ErrorCode::invalid_image, "the image would overlap the kernel");
    }
    Image image{address, std::vector<u8>(bytes.begin(), bytes.end()), 0};
    images_.reserve(images_.size() + 1);
    place(image.address, image.bytes);
    images_.push_back(std::move(image));
}

void Machine::set_entry(u64 address) {
    require_fresh();
    if (kernel_) {
        throw Error(ErrorCode::invalid_state, "the machine boots a kernel");
    }
    explicit_entry_ = address;
    hart_.pc = entry();
}

void Machine::load_kernel(std::span<const u8> file) {
    require_fresh();
    if (elf_entry_ || explicit_entry_) {
        throw Error(ErrorCode::invalid_state, "the machine boots firmware");
    }
    // Check everything before changing anything (INT-OP-002). The offset and
    // the size are the file's word, checked here against RAM.
    const KernelImage image = parse_kernel(file);
    if (image.load_offset > bus_.ram_size()) {
        throw Error(ErrorCode::invalid_image, "the kernel does not fit in RAM");
    }
    const u64 address = platform::ram_base + image.load_offset;
    require_fits(address, image.memory_size);
    for (const Image& other : images_) {
        if (overlap(address, image.memory_size, other.address,
                    other.bytes.size() + other.zero_tail)) {
            throw Error(ErrorCode::invalid_image, "the kernel would overlap an image");
        }
    }
    Kernel kernel{std::vector<u8>(file.begin(), file.end()), address, image.memory_size};
    kernel_ = std::move(kernel);
    reset();
}

void Machine::load_initrd(std::span<const u8> bytes) {
    require_fresh();
    // Check everything before changing anything (INT-OP-002).
    Layout layout = plan(bytes.size(), command_line_);
    require_room(layout);
    std::vector<u8> initrd(bytes.begin(), bytes.end());
    initrd_ = std::move(initrd);
    layout_ = std::move(layout);
    reset();
}

void Machine::set_command_line(std::string_view text) {
    require_fresh();
    if (text.size() > max_command_line || text.find('\0') != std::string_view::npos) {
        throw Error(ErrorCode::invalid_argument, "the command line is not acceptable");
    }
    Layout layout = plan(initrd_.size(), text);
    require_room(layout);
    std::string command_line(text);
    command_line_ = std::move(command_line);
    layout_ = std::move(layout);
    reset();
}

void Machine::reset() {
    if (jit_ != nullptr) {
        jit_->discard_all(); // what it was compiled from is about to go
    }
    bus_.reset();
    for (const Image& image : images_) {
        place(image.address, image.bytes, image.zero_tail);
    }
    if (!initrd_.empty()) {
        place(layout_.initrd_address, initrd_);
    }
    if (kernel_) {
        place(kernel_->address, kernel_->bytes);
    }
    place(layout_.device_tree_address, layout_.device_tree);
    hart_.reset(entry(), layout_.device_tree_address);
    hart_.set_sbi(kernel_ ? &sbi_ : nullptr);
    if (kernel_) {
        sbi_.start(hart_); // BEH-BOOT-008
    }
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

void Machine::trace_begin() {
    TraceSnapshot& before = trace_before_;
    before.pc = hart_.pc;
    before.privilege = hart_.privilege;
    before.instruction = 0;
    hart_.peek_instruction(before.instruction);
    if ((before.instruction & 3) != 3) {
        before.instruction &= 0xffff;
    }
    std::copy(std::begin(hart_.x), std::end(hart_.x), before.x);
    std::copy(std::begin(hart_.f), std::end(hart_.f), before.f);
    before.csrs.resize(std::size(traced_csrs));
    for (std::size_t index = 0; index < std::size(traced_csrs); ++index) {
        hart_.csr_read(traced_csrs[index], before.csrs[index]);
    }
    hart_.logged_stores().clear();
}

/// Appends the record of the step that trace_begin preceded: whatever the
/// hart's state now differs in.
void Machine::trace_end(u8 kind) {
    const TraceSnapshot& before = trace_before_;
    const std::size_t start = trace_.size();
    u8 header[trace::header_size] = {};
    header[4] = kind;
    header[5] = static_cast<u8>(before.privilege);
    store_le(header + 6, static_cast<u16>(hart_.id()));
    store_le(header + 8, before.pc);
    store_le(header + 16, before.instruction);
    trace_.insert(trace_.end(), header, header + sizeof(header));

    u32 changes = 0;
    for (u32 number = 0; number < 32; ++number) {
        if (hart_.x[number] != before.x[number]) {
            append_change(trace_, trace::integer_register, 8, number, 0, hart_.x[number]);
            ++changes;
        }
    }
    for (u32 number = 0; number < 32; ++number) {
        if (hart_.f[number] != before.f[number]) {
            append_change(trace_, trace::float_register, 8, number, 0, hart_.f[number]);
            ++changes;
        }
    }
    for (std::size_t index = 0; index < std::size(traced_csrs); ++index) {
        u64 value = 0;
        hart_.csr_read(traced_csrs[index], value);
        if (value != before.csrs[index]) {
            append_change(trace_, trace::csr, 8, traced_csrs[index], 0, value);
            ++changes;
        }
    }
    for (const Hart::LoggedStore& store : hart_.logged_stores()) {
        append_change(trace_, trace::memory, store.size, 0, store.address, store.value);
        ++changes;
    }
    hart_.logged_stores().clear();
    store_le(trace_.data() + start, static_cast<u32>(trace_.size() - start));
    store_le(trace_.data() + start + 20, changes);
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
        if (kernel_ && hart.privilege == privilege::machine) {
            // BEH-BOOT-009: a trap was taken that S-mode was not given, and
            // in a kernel boot there is no M-mode software to take it.
            throw Error(ErrorCode::unsupported, "a trap reached M-mode in a kernel boot");
        }
        if (hart.clock >= end) {
            return StopReason::budget_exhausted;
        }
        if (tracing_ && trace_.size() - trace_read_offset_ >= trace::buffer_limit) {
            return StopReason::trace_full;
        }

        if (hart.waiting) {
            if ((hart.pending_interrupts() & hart.mie) != 0) {
                hart.waiting = false; // whether or not the interrupt can be taken
            } else {
                // BEH-TIME-005: time jumps to the next timer deadline that
                // can end the wait, or to the end of the slice, whichever is
                // first.
                const u64 wake = hart.next_timer_event(true);
                if (wake < end) {
                    hart.skip_to(wake);
                    continue;
                }
                hart.skip_to(end);
                return wake != never ? StopReason::budget_exhausted : StopReason::idle;
            }
        }
        if (tracing_) {
            trace_begin();
        }
        if (const u64 ready = hart.deliverable_interrupts(); ready != 0) {
            hart.take_interrupt(ready);
            made_progress = true;
            if (tracing_) {
                trace_end(trace::trap);
            }
            continue;
        }

        if (watch_breakpoints && made_progress && is_breakpoint(hart.pc)) {
            return StopReason::breakpoint;
        }
        made_progress = true;

        if (hart.landing_pad_expected && !hart.check_landing_pad()) {
            if (tracing_) {
                trace_end(trace::trap);
            }
            continue; // trapped instead
        }

        // Run until the slice ends or a timer interrupt becomes pending, or
        // for one instruction while breakpoints need checking or the trace
        // is on.
        u64 burst_end = std::min(end, hart.next_timer_event(false));
        if (watch_breakpoints || tracing_) {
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
        const u64 clock_before = hart.clock;
        const u64 retired_before = hart.retired();
        // Compiled code runs neither while breakpoints are watched for nor
        // while the trace is on (IMP-TRACE-001).
        hart.run(!stepping && !watch_breakpoints && !tracing_);
        if (tracing_ && hart.clock != clock_before) {
            trace_end(hart.retired() != retired_before ? trace::retired : trace::trap);
        }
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
    hart_.note_write(address, bytes.size()); // IMP-INV-003
    std::copy(bytes.begin(), bytes.end(), memory);
}

u64 Machine::translate(u32 hart, u64 address, Access access) {
    require_hart(hart);
    if (access != Access::read && access != Access::write && access != Access::execute) {
        throw Error(ErrorCode::invalid_argument, "no such kind of access");
    }
    u64 physical = 0;
    if (!hart_.translate(address, access, physical)) {
        throw Error(ErrorCode::not_mapped, "the access would fault");
    }
    return physical;
}

u64 Machine::digest(bool with_memory) {
    Digest digest;
    Hart& hart = hart_;
    for (const u64 value : hart.x) {
        digest.add(value);
    }
    for (const u64 value : hart.f) {
        digest.add(value);
    }
    digest.add(hart.pc);
    digest.add(hart.privilege);
    digest.add(hart.clock);
    digest.add(hart.retired());
    // The CSRs with state of their own, which are the ones the trace reports.
    for (const u32 address : traced_csrs) {
        u64 value = 0;
        hart.csr_read(address, value);
        digest.add(value);
    }
    // fflags and frm again, as they are: the CSRs read as nothing while
    // floating point is switched off.
    digest.add(hart.fflags);
    digest.add(hart.frm);
    digest.add(hart.minstret_offset);
    digest.add(hart.mcycle_offset);
    digest.add(hart.mtime());
    digest.add(hart.mtimecmp);
    digest.add(hart.msip ? 1 : 0);
    digest.add(hart.waiting ? 1 : 0);
    digest.add(hart.landing_pad_expected ? 1 : 0);
    digest.add(hart.reservation_valid ? 1 : 0);
    if (hart.reservation_valid) {
        digest.add(hart.reservation_address);
        digest.add(hart.reservation_value);
        digest.add(hart.reservation_size);
    }
    if (with_memory) {
        bus_.add_ram_to(digest);
    }
    return digest.value();
}

void Machine::set_trace(bool enabled) {
    if (enabled != tracing_) {
        tracing_ = enabled;
        hart_.set_store_logging(enabled);
    }
}

std::size_t Machine::trace_read(u8* buffer, std::size_t capacity) {
    std::size_t copied = 0;
    while (trace_read_offset_ < trace_.size()) {
        const std::size_t size = load_le<u32>(trace_.data() + trace_read_offset_);
        if (size > capacity - copied) {
            if (copied == 0) {
                throw Error(ErrorCode::invalid_argument, "the buffer is too small for a record");
            }
            break;
        }
        std::copy_n(trace_.data() + trace_read_offset_, size, buffer + copied);
        copied += size;
        trace_read_offset_ += size;
    }
    if (trace_read_offset_ == trace_.size()) {
        trace_.clear();
        trace_read_offset_ = 0;
    }
    return copied;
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
