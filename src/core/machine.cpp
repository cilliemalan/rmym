#include "core/machine.hpp"

#include <algorithm>
#include <limits>
#include <memory>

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
    if (config.disks.size() > platform::max_disks) { // BEH-DEV-060
        throw Error(ErrorCode::invalid_argument, "there are too many disks");
    }
    for (const DiskConfig& disk : config.disks) {
        Disk::validate(disk); // INT-CFG-005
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
    return config;
}

constexpr u64 never = std::numeric_limits<u64>::max();

/// While a hart sleeps, the others return to the machine at least this often
/// in guest time, so that the sleeper, which follows their clocks, is woken
/// at about the time it is sent for.
constexpr u64 clock_quantum = 32768;

/// Every hart of a machine, as a set with a bit for each.
constexpr u64 every_hart(u32 count) noexcept {
    return count >= 64 ? ~u64{0} : (u64{1} << count) - 1;
}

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

HartArray::HartArray(u32 count, Bus& bus, u32 instructions_per_tick) {
    std::allocator<Hart> allocator;
    harts_ = allocator.allocate(count);
    for (; count_ < count; ++count_) {
        std::construct_at(harts_ + count_, count_, bus, instructions_per_tick);
    }
}

HartArray::~HartArray() {
    std::allocator<Hart> allocator;
    std::destroy_n(harts_, count_);
    allocator.deallocate(harts_, count_);
}

Machine::Machine(const MachineConfig& config)
    : config_(validated(config)), bus_(config.ram_mib * platform::mib),
      harts_(config.hart_count, bus_, config.instructions_per_tick),
      clint_(harts_.data(), harts_.size()), plic_(harts_.data(), harts_.size()),
      sbi_(bus_, uart_, power_, harts_.data(), harts_.size()),
      runners_(std::make_unique<Runner[]>(config.hart_count)) {
    group_.harts = harts_.data();
    group_.count = harts_.size();
    if (harts_.size() > 1) {
        for (Hart& hart : harts_) {
            hart.join(&group_);
        }
    }
    bus_.map(platform::power_base, platform::power_size, power_);
    bus_.map(platform::clint_base, platform::clint_size, clint_);
    bus_.map(platform::plic_base, platform::plic_size, plic_);
    bus_.map(platform::uart_base, platform::uart_size, uart_);
    uart_.connect(plic_, platform::uart_interrupt);
    // BEH-DEV-070: every slot is there, and the disks are in the first of
    // them, in the order configured (BEH-DEV-060).
    for (u32 slot = 0; slot < platform::virtio_slots; ++slot) {
        virtio_.push_back(std::make_unique<VirtioMmio>(bus_));
        virtio_[slot]->connect(plic_, platform::virtio_interrupt + slot, host_failed_);
        bus_.map(platform::virtio_base + platform::virtio_slot_size * slot,
                 platform::virtio_slot_size, *virtio_[slot]);
    }
    for (const DiskConfig& disk : config_.disks) {
        disks_.push_back(std::make_unique<Disk>(disk));
        virtio_[disks_.size() - 1]->attach(*disks_.back());
    }

    layout_ = plan(0, {});

    if (has_jit() && config_.tier_policy != TierPolicy::interpreter_only) {
        jit::Options options;
        options.forced = config_.tier_policy == TierPolicy::jit_forced;
        options.threads = config_.jit_threads;
        options.cache_size = std::size_t{config_.jit_cache_kib} << 10;
        options.ram_size = bus_.ram_size();
        options.harts = harts_.size();
        jit_ = std::make_unique<jit::Jit>(options, &Hart::interpret_for_compiled,
                                          &Hart::compute_fp_for_compiled);
        for (Hart& hart : harts_) {
            hart.attach_jit(jit_.get(), config_.jit_threshold != 0 ? config_.jit_threshold
                                                                   : default_jit_threshold);
        }
    }

    reset();
}

Machine::~Machine() {
    // INT-C-003: no thread outlives the machine.
    {
        const std::lock_guard lock(group_.mutex);
        quitting_ = true;
    }
    slice_begins_.notify_all();
    for (u32 index = 0; index < harts_.size(); ++index) {
        if (runners_[index].thread.joinable()) {
            runners_[index].thread.join();
        }
    }
}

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
    tree.virtio_devices = static_cast<u32>(config_.disks.size());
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
    for (Hart& hart : harts_) {
        hart.pc = entry();
    }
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
    for (Hart& hart : harts_) {
        hart.pc = entry();
    }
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
    for (Hart& hart : harts_) {
        hart.reset(entry(), layout_.device_tree_address);
        hart.set_sbi(kernel_ ? &sbi_ : nullptr);
        if (kernel_) {
            sbi_.start(hart); // BEH-BOOT-008
        }
    }
    host_failed_.store(false, std::memory_order_release);
    state_ = State::fresh;
}

// --- Running --------------------------------------------------------------------

void Machine::request_stop() noexcept {
    // Order matters: see the matching sequence in run_hart. Nothing here
    // locks or allocates, so that a signal handler may call it
    // (INT-RUN-002). A hart that sleeps is not woken by this: the harts that
    // run end the slice, and that wakes it.
    stop_requested_.store(true, std::memory_order_seq_cst);
    for (Hart& hart : harts_) {
        hart.posted.fetch_or(post::stop, std::memory_order_seq_cst);
        hart.stop_at.store(0, std::memory_order_seq_cst);
    }
}

/// The machine's time, in the units of a hart's clock: as far as any hart
/// has come. After a slice that ran to its end that is every hart's clock;
/// after one that ended early, the harts behind it make up the difference
/// in the next (BEH-RUN-002).
u64 Machine::time() const noexcept {
    u64 latest = 0;
    for (u32 index = 0; index < harts_.size(); ++index) {
        latest = std::max(latest, harts_[index].clock);
    }
    return latest;
}

void Machine::trace_begin(u32 index) {
    Hart& hart = harts_[index];
    TraceSnapshot& before = runners_[index].trace_before;
    before.pc = hart.pc;
    before.privilege = hart.privilege;
    before.instruction = 0;
    hart.peek_instruction(before.instruction);
    if ((before.instruction & 3) != 3) {
        before.instruction &= 0xffff;
    }
    std::copy(std::begin(hart.x), std::end(hart.x), before.x);
    std::copy(std::begin(hart.f), std::end(hart.f), before.f);
    before.csrs.resize(std::size(traced_csrs));
    for (std::size_t csr = 0; csr < std::size(traced_csrs); ++csr) {
        hart.csr_read(traced_csrs[csr], before.csrs[csr]);
    }
    hart.logged_stores().clear();
}

/// Appends the record of the step that trace_begin preceded: whatever the
/// hart's state now differs in.
void Machine::trace_end(u32 index, u8 kind) {
    Hart& hart = harts_[index];
    const TraceSnapshot& before = runners_[index].trace_before;
    std::vector<u8> record;
    u8 header[trace::header_size] = {};
    header[4] = kind;
    header[5] = static_cast<u8>(before.privilege);
    store_le(header + 6, static_cast<u16>(hart.id()));
    store_le(header + 8, before.pc);
    store_le(header + 16, before.instruction);
    record.insert(record.end(), header, header + sizeof(header));

    u32 changes = 0;
    for (u32 number = 0; number < 32; ++number) {
        if (hart.x[number] != before.x[number]) {
            append_change(record, trace::integer_register, 8, number, 0, hart.x[number]);
            ++changes;
        }
    }
    for (u32 number = 0; number < 32; ++number) {
        if (hart.f[number] != before.f[number]) {
            append_change(record, trace::float_register, 8, number, 0, hart.f[number]);
            ++changes;
        }
    }
    for (std::size_t csr = 0; csr < std::size(traced_csrs); ++csr) {
        u64 value = 0;
        hart.csr_read(traced_csrs[csr], value);
        if (value != before.csrs[csr]) {
            append_change(record, trace::csr, 8, traced_csrs[csr], 0, value);
            ++changes;
        }
    }
    for (const Hart::LoggedStore& store : hart.logged_stores()) {
        append_change(record, trace::memory, store.size, 0, store.address, store.value);
        ++changes;
    }
    hart.logged_stores().clear();
    store_le(record.data(), static_cast<u32>(record.size()));
    store_le(record.data() + 20, changes);

    // The harts' records are in the order the harts came here.
    const std::lock_guard lock(trace_mutex_);
    trace_.insert(trace_.end(), record.begin(), record.end());
    trace_unread_.fetch_add(record.size(), std::memory_order_relaxed);
}

/// Has every other hart end its part of the slice (IMP-THR-003).
void Machine::halt_others(u32 index) noexcept {
    halt_.store(true, std::memory_order_seq_cst);
    for (u32 other = 0; other < harts_.size(); ++other) {
        if (other != index) {
            harts_[other].post(post::stop);
        }
    }
}

/// Does to a hart what other harts have posted to it, in `bits`: on the
/// hart's own thread at an instruction boundary, or on the caller's between
/// slices.
void Machine::apply_posted(Hart& hart, u32 bits) {
    if ((bits & post::start) != 0 &&
        hart.hsm_state.load(std::memory_order_seq_cst) == hsm::start_pending) {
        hart.start_as_asked(); // BEH-SBI-010
    }
    if ((bits & post::ipi) != 0 && hart.hsm_state.load(std::memory_order_relaxed) != hsm::stopped) {
        hart.mip |= interrupt::ssi; // BEH-SBI-008
    }
    if ((bits & post::fence) != 0) {
        hart.flush_tlb(); // BEH-SBI-009
    }
    if ((bits & post::revoke) != 0) {
        hart.revoke_writes();
    }
    if ((bits & post::quiesce) != 0) {
        hart.forget_compiled();
    }
}

/// Leaves nothing between the harts undone at the end of a slice: what was
/// posted to a hart that had already finished is done now, so that the
/// machine's state between slices is all in its harts, memory and devices
/// (BEH-TIME-007, INT-SNAP-001). A stop request is the next slice's.
void Machine::settle() {
    for (Hart& hart : harts_) {
        // A remote fence the hart had asked for and not yet seen done.
        const u64 targets = hart.take_fence_targets() & every_hart(harts_.size());
        for (u32 other = 0; other < harts_.size(); ++other) {
            if (((targets >> other) & 1) != 0) {
                harts_[other].flush_tlb();
            }
        }
    }
    for (Hart& hart : harts_) {
        const u32 bits = hart.posted.fetch_and(post::stop, std::memory_order_seq_cst);
        apply_posted(hart, bits & ~post::stop);
    }
}

/// Does what other harts and the frontend have asked of a hart since it last
/// looked, on the hart's own thread, at an instruction boundary. Returns how
/// the hart's part of the slice ended, if it thereby did.
Machine::End Machine::act_on_posted(u32 index) {
    Hart& hart = harts_[index];
    const u32 bits = hart.take_posted();
    apply_posted(hart, bits);
    if ((bits & post::awaited) != 0) {
        // Whoever asked waits to hear of it.
        const std::lock_guard lock(group_.mutex);
        group_.changed.notify_all();
    }
    if ((bits & post::stop) != 0) {
        // The frontend's request ends the slice for every hart, and one of
        // them answers for it. Whichever hart sees the request says so to
        // the rest before any of them takes it, so that none finds it taken
        // and nothing said, and runs on.
        if (stop_requested_.load(std::memory_order_seq_cst)) {
            halt_.store(true, std::memory_order_seq_cst);
        }
        if (halt_.load(std::memory_order_seq_cst)) {
            return stop_requested_.exchange(false, std::memory_order_seq_cst) ? End::stop_requested
                                                                              : End::halted;
        }
    }
    return End::none;
}

/// Posts `bits`, which are among post::awaited, to the harts in `targets`
/// other than the hart itself, and returns once each of them has acted on
/// them or is parked, which is as good: a parked hart acts on what is posted
/// before it executes anything more. So when this returns, no hart executes
/// another instruction without having done what was asked.
///
/// The hart that calls is parked while it waits, so two harts that ask this
/// of each other at once do not wait for each other; what is asked of it
/// meanwhile it acts on before it executes anything, like any parked hart.
/// It is called only from run_hart, between instructions and outside
/// compiled code, which is what makes it safe to be parked there.
void Machine::bring_together(u32 index, u64 targets, u32 bits) {
    targets &= every_hart(harts_.size()) & ~(u64{1} << index);
    if (targets == 0) {
        return;
    }
    for (u32 other = 0; other < harts_.size(); ++other) {
        if (((targets >> other) & 1) != 0) {
            harts_[other].post(bits);
        }
    }
    std::unique_lock lock(group_.mutex);
    runners_[index].parked = true;
    group_.changed.notify_all();
    group_.changed.wait(lock, [&] {
        for (u32 other = 0; other < harts_.size(); ++other) {
            if (((targets >> other) & 1) != 0 && !runners_[other].parked &&
                (harts_[other].posted.load(std::memory_order_seq_cst) & bits) != 0) {
                return false;
            }
        }
        return true;
    });
    runners_[index].parked = false;
}

/// Carries out what the JIT waits for every hart for: pages that compiled
/// code is to be made from, to which no hart may go on storing unnoticed,
/// and a full cache, which no hart may be inside when it is discarded
/// (IMP-JIT-023).
void Machine::sync_jit(u32 index) {
    const jit::Jit::Sync sync = jit_->begin_sync();
    if (!sync) {
        return; // another hart has seen to it
    }
    const u32 bits = sync.discard ? post::quiesce : post::revoke;
    bring_together(index, every_hart(harts_.size()), bits);
    if (sync.discard) {
        harts_[index].forget_compiled();
    } else {
        harts_[index].revoke_writes();
    }
    jit_->finish_sync(sync);
}

/// Whether every other hart that still runs in this slice has brought its
/// clock to `target`, or sleeps until then or later. A hart that has not is
/// asked to tell when it has. With the group's mutex held.
bool Machine::others_have_reached(u32 index, u64 target) {
    for (u32 other = 0; other < harts_.size(); ++other) {
        Runner& runner = runners_[other];
        if (other == index || runner.finished) {
            continue;
        }
        if (runner.sleeping) {
            if (runner.sleeps_until < target) {
                return false; // it wakes first, and tells then
            }
            continue;
        }
        if (harts_[other].published_clock() >= target) {
            continue;
        }
        if (runner.tell_at.load(std::memory_order_seq_cst) > target) {
            // The hart stores its clock and then loads this; so one of the
            // two sees the other.
            runner.tell_at.store(target, std::memory_order_seq_cst);
            harts_[other].kick();
        }
        if (harts_[other].published_clock() < target) {
            return false;
        }
    }
    return true;
}

/// Puts a hart to sleep that waits for an interrupt, or to be started, and
/// that nothing of its own will wake before its clock is `target`: its next
/// timer deadline, or the end of the slice. Its thread blocks
/// (IMP-THR-005).
///
/// Returns true when the hart may take its clock to `target`: every other
/// hart has come that far or sleeps beyond it, so nothing they do can wake
/// it earlier in guest time. Returns false when something was posted to it
/// instead; its clock is then where the other harts' clocks are, as if it
/// had waited that long (BEH-TIME-005, BEH-TIME-007).
bool Machine::sleep_until(u32 index, u64 target) {
    Hart& hart = harts_[index];
    Runner& runner = runners_[index];
    std::unique_lock lock(group_.mutex);
    runner.sleeping = true;
    runner.parked = true;
    runner.sleeps_until = target;
    hart.publish_clock();
    hart.take_posted_clock(); // what was posted before now did not wake it
    // Before the look at `posted` below; Hart::post is the mirror of this.
    group_.blocked.fetch_add(1, std::memory_order_seq_cst);
    // The harts that run now return to the machine every so often, so that
    // this one can follow their clocks; and those that wait look again.
    for (u32 other = 0; other < harts_.size(); ++other) {
        if (other != index && !runners_[other].finished && !runners_[other].sleeping) {
            harts_[other].kick();
        }
    }
    group_.changed.notify_all();
    group_.changed.wait(lock, [&] {
        return hart.posted.load(std::memory_order_seq_cst) != 0 ||
               others_have_reached(index, target);
    });
    const bool woken = hart.posted.load(std::memory_order_seq_cst) != 0;
    runner.sleeping = false;
    runner.parked = false;
    group_.blocked.fetch_sub(1, std::memory_order_seq_cst);
    if (woken) {
        // It slept until the time of the hart that woke it, if that hart
        // said what its time was, and otherwise until the time the harts
        // that still run have all reached. Never beyond what it slept for.
        u64 now = hart.take_posted_clock();
        if (now == never) {
            for (u32 other = 0; other < harts_.size(); ++other) {
                if (other != index && !runners_[other].finished) {
                    now = std::min(now, harts_[other].published_clock());
                }
            }
        }
        if (now != never) {
            hart.skip_to(std::min(now, target));
        }
    }
    hart.publish_clock();
    group_.changed.notify_all(); // a hart that slept behind this one looks again
    return !woken;
}

Machine::End Machine::run_hart(u32 index, u64 end, bool stepping) {
    Hart& hart = harts_[index];
    Runner& runner = runners_[index];
    // Whether other harts run beside this one.
    const bool together = together_;
    const bool watch_breakpoints = !stepping && !runner.breakpoints.empty();
    // A slice that starts on a breakpoint must get past it.
    bool made_progress = false;

    for (;;) {
        if (hart.posted.load(std::memory_order_relaxed) != 0) {
            if (const End ended = act_on_posted(index); ended != End::none) {
                return ended;
            }
        }
        if (jit_ != nullptr && jit_->sync_wanted()) [[unlikely]] {
            sync_jit(index);
        }
        if (const u64 targets = hart.take_fence_targets(); targets != 0) [[unlikely]] {
            bring_together(index, targets, post::fence); // BEH-SBI-009
        }

        switch (power_.request()) {
        case PowerRequest::power_off:
            return End::power_off;
        case PowerRequest::reset:
            return End::reset;
        case PowerRequest::none:
            break;
        }
        if (host_failed_.load(std::memory_order_acquire)) [[unlikely]] {
            return End::host_error; // BEH-DEV-067
        }
        if (kernel_ && hart.privilege == privilege::machine) {
            // BEH-BOOT-009: a trap was taken that S-mode was not given, and
            // in a kernel boot there is no M-mode software to take it.
            throw Error(ErrorCode::unsupported, "a trap reached M-mode in a kernel boot");
        }
        if (hart.clock >= end) {
            return End::budget;
        }
        if (tracing_ && trace_unread_.load(std::memory_order_relaxed) >= trace::buffer_limit) {
            return End::trace_full;
        }

        if (together) {
            // The harts that sleep follow this clock, and one of them may
            // be waiting for it to come this far.
            hart.publish_clock();
            if (hart.clock >= runner.tell_at.load(std::memory_order_seq_cst)) {
                const std::lock_guard lock(group_.mutex);
                runner.tell_at.store(never, std::memory_order_seq_cst);
                group_.changed.notify_all();
            }
        }

        const u32 state = hart.hsm_state.load(std::memory_order_relaxed);
        if (state == hsm::stopped || state == hsm::start_pending) {
            // BEH-SBI-010: it executes nothing until another hart starts it,
            // which is posted to it.
            if (together && !sleep_until(index, end)) {
                continue;
            }
            hart.skip_to(end);
            return End::idle;
        }
        if (hart.waiting) {
            if ((hart.pending_interrupts() & hart.mie) != 0) {
                hart.waiting = false; // whether or not the interrupt can be taken
                if (state == hsm::suspended) {
                    hart.hsm_state.store(hsm::started, std::memory_order_seq_cst);
                }
            } else {
                // BEH-TIME-005: time jumps to the next timer deadline that
                // can end the wait, or to the end of the slice, whichever is
                // first; among several harts, once the others have come
                // that far.
                const u64 wake = hart.next_timer_event(true);
                const u64 target = std::min(wake, end);
                if (together && !sleep_until(index, target)) {
                    continue;
                }
                hart.skip_to(target);
                if (target < end) {
                    continue;
                }
                return wake != never ? End::budget : End::idle;
            }
        }
        if (tracing_) {
            trace_begin(index);
        }
        if (const u64 ready = hart.deliverable_interrupts(); ready != 0) {
            hart.take_interrupt(ready);
            made_progress = true;
            if (tracing_) {
                trace_end(index, trace::trap);
            }
            continue;
        }

        if (watch_breakpoints && made_progress &&
            std::binary_search(runner.breakpoints.begin(), runner.breakpoints.end(), hart.pc)) {
            return End::breakpoint;
        }
        made_progress = true;

        if (hart.landing_pad_expected && !hart.check_landing_pad()) {
            if (tracing_) {
                trace_end(index, trace::trap);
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
        // And no further than where a hart that sleeps wants to hear of it,
        // nor for long at a time while one sleeps.
        const auto told_by = [&]() noexcept {
            const u64 quantum = group_.blocked.load(std::memory_order_seq_cst) != 0
                                    ? hart.clock + clock_quantum
                                    : never;
            return std::min(quantum, runner.tell_at.load(std::memory_order_seq_cst));
        };
        if (together) {
            burst_end = std::min(burst_end, told_by());
        }

        // Whoever wants the hart back stores what it wants and then zeroes
        // stop_at: request_stop, Hart::post, and a hart going to sleep.
        // Storing stop_at here and then loading what they stored means one
        // of the two always sees the other, so nothing asked is lost.
        hart.stop_at.store(burst_end, std::memory_order_seq_cst);
        if (hart.posted.load(std::memory_order_seq_cst) != 0) {
            continue;
        }
        if (together && told_by() < burst_end) {
            continue;
        }
        const u64 clock_before = hart.clock;
        const u64 retired_before = hart.retired();
        // Compiled code runs neither while breakpoints are watched for nor
        // while the trace is on (IMP-TRACE-001).
        hart.run(!stepping && !watch_breakpoints && !tracing_);
        if (tracing_ && hart.clock != clock_before) {
            trace_end(index, hart.retired() != retired_before ? trace::retired : trace::trap);
        }
    }
}

/// A hart's part of a slice, on whichever thread it is to run.
void Machine::run_slice(u32 index, u64 end, bool stepping) {
    Hart& hart = harts_[index];
    End ended = End::fatal;
    hart.enter_host_fp();
    try {
        ended = run_hart(index, end, stepping);
    } catch (...) {
        // BEH-RUN-001: the machine cannot continue.
        ended = End::fatal;
    }
    hart.leave_host_fp();
    runners_[index].ended = ended;
    if (together_ && ended != End::budget && ended != End::idle && ended != End::halted) {
        halt_others(index);
    }
}

void Machine::start_threads() {
    for (u32 index = 0; index < harts_.size(); ++index) {
        if (!runners_[index].thread.joinable()) {
            runners_[index].thread = std::thread([this, index] { hart_thread(index); });
        }
    }
}

/// What the thread of a hart does: its part of each slice, and nothing in
/// between (IMP-THR-001).
void Machine::hart_thread(u32 index) {
    std::unique_lock lock(group_.mutex);
    u64 seen = 0;
    for (;;) {
        slice_begins_.wait(lock, [&] { return quitting_ || slice_number_ != seen; });
        if (quitting_) {
            return;
        }
        seen = slice_number_;
        const u64 end = slice_end_;
        lock.unlock();
        run_slice(index, end, false);
        lock.lock();
        runners_[index].finished = true;
        runners_[index].parked = true;
        --running_;
        // The caller waits for the last hart; and harts wait for this one.
        group_.changed.notify_all();
    }
}

RunResult Machine::advance(u64 end, std::optional<u32> step) {
    RunResult result;
    const u64 before = time();
    const u32 count = harts_.size();
    state_ = State::running;
    halt_.store(false, std::memory_order_seq_cst);

    if (step || count == 1) {
        // One hart, on this thread.
        const u32 index = step.value_or(0);
        Runner& runner = runners_[index];
        together_ = false;
        if (count > 1) {
            const std::lock_guard lock(group_.mutex);
            runner.parked = false;
        }
        run_slice(index, end, step.has_value());
        if (count > 1) {
            const std::lock_guard lock(group_.mutex);
            runner.parked = true;
        }
    } else {
        // IMP-THR-002: every hart is given the slice and released, and this
        // thread does nothing until they have all stopped.
        start_threads();
        std::unique_lock lock(group_.mutex);
        together_ = true;
        for (u32 index = 0; index < count; ++index) {
            Runner& runner = runners_[index];
            runner.parked = false;
            runner.finished = false;
            runner.sleeping = false;
            runner.ended = End::none;
            runner.tell_at.store(never, std::memory_order_seq_cst);
            harts_[index].publish_clock();
        }
        running_ = count;
        slice_end_ = end;
        ++slice_number_;
        slice_begins_.notify_all();
        group_.changed.wait(lock, [&] { return running_ == 0; });
        together_ = false;
    }

    if (count > 1) {
        settle();
    }

    // The reason of the slice is the gravest of the harts'.
    static constexpr auto gravity = [](End ended) noexcept {
        switch (ended) {
        case End::fatal:
            return 9;
        case End::host_error:
            return 8;
        case End::power_off:
            return 7;
        case End::reset:
            return 6;
        case End::breakpoint:
            return 5;
        case End::trace_full:
            return 4;
        case End::stop_requested:
            return 3;
        case End::budget:
            return 2;
        case End::idle:
            return 1;
        default:
            return 0;
        }
    };
    End ended = End::none;
    for (u32 index = step.value_or(0); index < (step ? *step + 1 : count); ++index) {
        if (gravity(runners_[index].ended) > gravity(ended)) {
            ended = runners_[index].ended;
            result.hart = index;
        }
    }

    switch (ended) {
    case End::fatal:
        state_ = State::failed;
        result.reason = StopReason::fatal_error;
        return result;
    case End::host_error:
        state_ = State::host_failed;
        result.reason = StopReason::host_error;
        return result;
    case End::power_off:
        result.reason = StopReason::power_off;
        result.exit_code = power_.exit_code();
        result.hart = power_.hart(); // every hart saw it; one asked
        state_ = State::powered_off;
        break;
    case End::reset:
        result.reason = StopReason::reset;
        result.hart = power_.hart();
        break;
    case End::breakpoint:
        result.reason = StopReason::breakpoint;
        break;
    case End::trace_full:
        result.reason = StopReason::trace_full;
        break;
    case End::stop_requested:
        result.reason = StopReason::stop_requested;
        break;
    case End::idle:
        result.reason = step ? StopReason::breakpoint : StopReason::idle;
        result.hart = step.value_or(0);
        break;
    default:
        result.reason = step ? StopReason::breakpoint : StopReason::budget_exhausted;
        result.hart = step.value_or(0);
        break;
    }
    const u64 per_tick = config_.instructions_per_tick;
    result.ticks = time() / per_tick - before / per_tick;
    if (ended == End::reset) {
        reset(); // BEH-RUN-003
    }
    return result;
}

/// BEH-RUN-003.
void Machine::require_runnable() const {
    if (state_ == State::powered_off || state_ == State::failed || state_ == State::host_failed) {
        throw Error(ErrorCode::invalid_state, "the machine has stopped for good");
    }
}

RunResult Machine::run(u64 ticks) {
    require_runnable();
    const u64 per_tick = config_.instructions_per_tick;
    const u64 now = time();
    if (ticks > (never - now) / per_tick) {
        throw Error(ErrorCode::invalid_argument, "the slice is too long");
    }
    return advance(now + ticks * per_tick, std::nullopt);
}

RunResult Machine::step(u32 hart) {
    require_hart(hart);
    require_runnable();
    if (harts_[hart].clock == never) {
        throw Error(ErrorCode::invalid_state, "guest time is exhausted");
    }
    return advance(harts_[hart].clock + 1, hart);
}

// --- Devices --------------------------------------------------------------------

void Machine::commit_disk(u32 disk) {
    if (disk >= disks_.size()) {
        throw Error(ErrorCode::invalid_argument, "no such disk");
    }
    if (state_ == State::failed) { // INT-DISK-001
        throw Error(ErrorCode::invalid_state, "the machine has failed");
    }
    disks_[disk]->commit();
}

void Machine::uart_write(std::span<const u8> bytes) {
    uart_.supply(bytes.data(), bytes.size());
}

std::size_t Machine::uart_read(u8* buffer, std::size_t capacity) noexcept {
    return uart_.take(buffer, capacity);
}

// --- Inspection -----------------------------------------------------------------

Hart& Machine::hart(u32 index) {
    require_hart(index);
    return harts_[index];
}

u64 Machine::read_register(u32 hart, u32 number) const {
    require_hart(hart);
    const Hart& state = harts_[hart];
    if (number < reg::f0) {
        return state.x[number];
    }
    if (number < reg::pc) {
        return state.f[number - reg::f0];
    }
    if (number == reg::pc) {
        return state.pc;
    }
    throw Error(ErrorCode::invalid_argument, "no such register");
}

void Machine::write_register(u32 hart, u32 number, u64 value) {
    require_hart(hart);
    Hart& state = harts_[hart];
    if (number < reg::f0) {
        if (number != 0) {
            state.x[number] = value;
        }
    } else if (number < reg::pc) {
        state.f[number - reg::f0] = value;
    } else if (number == reg::pc) {
        state.pc = value & ~u64{1}; // instructions are 16-bit aligned
    } else {
        throw Error(ErrorCode::invalid_argument, "no such register");
    }
}

u64 Machine::read_csr(u32 hart, u32 address) {
    require_hart(hart);
    u64 value = 0;
    if (address > 0xfff || !harts_[hart].csr_read(address, value)) {
        throw Error(ErrorCode::invalid_argument, "the CSR cannot be read");
    }
    return value;
}

void Machine::write_csr(u32 hart, u32 address, u64 value) {
    require_hart(hart);
    if (address > 0xfff || !harts_[hart].csr_write(address, value, false)) {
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
    const RamWrite held = harts_[0].note_write(address, bytes.size()); // IMP-INV-003
    std::copy(bytes.begin(), bytes.end(), memory);
}

u64 Machine::translate(u32 hart, u64 address, Access access) {
    require_hart(hart);
    if (access != Access::read && access != Access::write && access != Access::execute) {
        throw Error(ErrorCode::invalid_argument, "no such kind of access");
    }
    u64 physical = 0;
    if (!harts_[hart].translate(address, access, physical)) {
        throw Error(ErrorCode::not_mapped, "the access would fault");
    }
    return physical;
}

u64 Machine::digest(bool with_memory) {
    Digest digest;
    for (Hart& hart : harts_) {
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
        // The CSRs with state of their own, which are the ones the trace
        // reports.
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
        digest.add(hart.mtimecmp.load(std::memory_order_relaxed));
        digest.add(hart.msip.load(std::memory_order_relaxed) ? 1 : 0);
        digest.add(hart.waiting ? 1 : 0);
        digest.add(hart.landing_pad_expected ? 1 : 0);
        digest.add(hart.reservation_valid ? 1 : 0);
        if (hart.reservation_valid) {
            digest.add(hart.reservation_address);
            digest.add(hart.reservation_value);
            digest.add(hart.reservation_size);
        }
        // Which harts are started, where there is more to say than that
        // every one is.
        if (const u32 state = hart.hsm_state.load(std::memory_order_relaxed);
            state != hsm::started) {
            digest.add(state);
            digest.add(hart.start_pc);
            digest.add(hart.start_opaque);
        }
    }
    if (with_memory) {
        bus_.add_ram_to(digest);
        // IMP-DISK-005: what the guest wrote to its disks, with the disk it
        // wrote it to. A disk that was not written to adds nothing.
        for (u32 index = 0; index < disks_.size(); ++index) {
            if (disks_[index]->delta_blocks() != 0) {
                digest.add(index);
                disks_[index]->add_delta_to(digest);
            }
        }
    }
    return digest.value();
}

void Machine::set_trace(bool enabled) {
    if (enabled != tracing_) {
        tracing_ = enabled;
        for (Hart& hart : harts_) {
            hart.set_store_logging(enabled);
        }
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
    trace_unread_.fetch_sub(copied, std::memory_order_relaxed);
    if (trace_read_offset_ == trace_.size()) {
        trace_.clear();
        trace_read_offset_ = 0;
    }
    return copied;
}

void Machine::add_breakpoint(u32 hart, u64 address) {
    require_hart(hart);
    std::vector<u64>& breakpoints = runners_[hart].breakpoints;
    const auto position = std::lower_bound(breakpoints.begin(), breakpoints.end(), address);
    if (position == breakpoints.end() || *position != address) {
        breakpoints.insert(position, address);
    }
}

void Machine::remove_breakpoint(u32 hart, u64 address) {
    require_hart(hart);
    std::vector<u64>& breakpoints = runners_[hart].breakpoints;
    const auto position = std::lower_bound(breakpoints.begin(), breakpoints.end(), address);
    if (position == breakpoints.end() || *position != address) {
        throw Error(ErrorCode::invalid_argument, "no such breakpoint");
    }
    breakpoints.erase(position);
}

} // namespace mym
