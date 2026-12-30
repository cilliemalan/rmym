// Snapshots of a machine (INT-SNAP, IMP-SNAP): Machine::snapshot and
// Machine::restore. Each part of a machine writes and reads its own section:
// the harts in hart.cpp, the devices beside their models, RAM in bus.cpp.
// What is here is the order of the sections and the machine's own.
#include "core/snapshot.hpp"

#include <algorithm>
#include <cstring>
#include <memory>

#include "core/kernel.hpp"
#include "core/machine.hpp"
#include "core/version.hpp"

namespace mym {

namespace {

// The states a machine can be in between slices, as a snapshot numbers them.
constexpr u32 state_fresh = 0;
constexpr u32 state_running = 1;
constexpr u32 state_powered_off = 2;

/// As Machine::set_command_line allows.
constexpr std::size_t max_command_line = 65536;

} // namespace

std::vector<u8> Machine::snapshot() {
    if (state_ == State::failed || state_ == State::host_failed) { // INT-SNAP-005
        throw Error(ErrorCode::invalid_state, "the machine has failed");
    }
    // INT-SNAP-007: a disk file that cannot be read fails the snapshot
    // before any of it is made.
    for (const std::unique_ptr<Disk>& disk : disks_) {
        disk->file_digest();
    }
    std::vector<u8> bytes;
    SnapshotWriter out(bytes);
    out.bytes(snapshot::magic);
    out.word(snapshot::format_version);
    out.word(static_cast<u32>(version_number())); // INT-SNAP-002

    out.begin_section(snapshot::configuration);
    out.word(config_.hart_count);
    out.word(config_.instructions_per_tick);
    out.quad(config_.ram_mib);
    // What of a disk is the machine's: not its file, nor whether it may be
    // committed, which whoever restores says again (INT-SNAP-006).
    out.word(static_cast<u32>(config_.disks.size()));
    for (const DiskConfig& disk : config_.disks) {
        out.flag(disk.read_only);
        out.quad(disk.read_only ? 0 : disk.write_capacity);
    }
    out.end_section();

    // The machine's own: what state it is in, and what it reloads at a
    // reset, which a restored machine must be able to do as well.
    out.begin_section(snapshot::machine);
    out.word(state_ == State::fresh         ? state_fresh
             : state_ == State::powered_off ? state_powered_off
                                            : state_running);
    out.flag(elf_entry_.has_value());
    out.quad(elf_entry_.value_or(0));
    out.flag(explicit_entry_.has_value());
    out.quad(explicit_entry_.value_or(0));
    out.counted({reinterpret_cast<const u8*>(command_line_.data()), command_line_.size()});
    out.counted(initrd_);
    out.flag(kernel_.has_value());
    out.counted(kernel_ ? std::span<const u8>(kernel_->bytes) : std::span<const u8>());
    out.word(static_cast<u32>(images_.size()));
    for (const Image& image : images_) {
        out.quad(image.address);
        out.quad(image.zero_tail);
        out.counted(image.bytes);
    }
    out.end_section();

    for (const Hart& hart : harts_) {
        out.begin_section(snapshot::hart);
        hart.save(out);
        out.end_section();
    }
    // IMP-SNAP-003: a section for each device that has state. The CLINT's
    // is in the harts.
    out.begin_section(snapshot::plic);
    plic_.save(out);
    out.end_section();
    out.begin_section(snapshot::uart);
    uart_.save(out);
    out.end_section();
    out.begin_section(snapshot::power);
    power_.save(out);
    out.end_section();
    for (u32 slot = 0; slot < disks_.size(); ++slot) {
        out.begin_section(snapshot::virtio);
        virtio_[slot]->save(out);
        out.end_section();
    }

    bus_.save_ram(out);

    out.begin_section(snapshot::end);
    out.end_section();
    return bytes;
}

std::unique_ptr<Machine> Machine::restore(std::span<const u8> snapshot, const MachineConfig& host) {
    using snapshot::require;
    SnapshotReader in(snapshot);
    const std::span<const u8> magic = in.bytes(sizeof(snapshot::magic));
    require(std::equal(magic.begin(), magic.end(), std::begin(snapshot::magic)),
            "this is not a snapshot");
    if (in.word() != snapshot::format_version) {
        // INT-SNAP-002: another version's, which this one does not read.
        throw Error(ErrorCode::unsupported, "the snapshot is of a format this mym does not read");
    }
    in.word(); // the mym version that wrote it: the format is what decides

    SnapshotReader configuration = in.section(snapshot::configuration);
    MachineConfig config = host;
    config.hart_count = configuration.word();
    config.instructions_per_tick = configuration.word();
    config.ram_mib = configuration.quad();
    const u32 disk_count = configuration.word();
    require(disk_count <= platform::max_disks, "the configuration is out of range");
    if (disk_count != config.disks.size()) {
        // INT-SNAP-006. Not the snapshot's fault: the files were not named.
        throw Error(ErrorCode::disk_mismatch,
                    "the snapshot's disks and the files given are not as many");
    }
    for (DiskConfig& disk : config.disks) {
        disk.read_only = configuration.flag();
        disk.write_capacity = configuration.quad();
        require(disk.write_capacity % disk::block_size == 0,
                "a disk's write capacity is not whole blocks");
    }
    configuration.done();
    // Checked here, so that what a snapshot gets wrong is the snapshot's
    // fault and not an argument's.
    require(config.hart_count >= 1 && config.hart_count <= 64 &&
                config.instructions_per_tick != 0 && config.ram_mib >= platform::min_ram_mib &&
                config.ram_mib <= platform::max_ram_mib,
            "the configuration is out of range");

    auto machine = std::make_unique<Machine>(config);
    machine->load(in);
    return machine;
}

/// Reads everything after the configuration into a machine just made from
/// it, which is in its reset state with nothing loaded.
void Machine::load(SnapshotReader& in) {
    using snapshot::require;

    SnapshotReader own = in.section(snapshot::machine);
    const u32 state = own.word();
    require(state <= state_powered_off, "the machine is in no state");
    const bool has_elf_entry = own.flag();
    const u64 elf_entry = own.quad();
    const bool has_explicit_entry = own.flag();
    const u64 explicit_entry = own.quad();
    const std::span<const u8> command_line = own.counted();
    const std::span<const u8> initrd = own.counted();
    const bool has_kernel = own.flag();
    const std::span<const u8> kernel = own.counted();
    require(command_line.size() <= max_command_line &&
                std::find(command_line.begin(), command_line.end(), u8{0}) == command_line.end(),
            "the command line is not one");
    require(!has_kernel || (!has_elf_entry && !has_explicit_entry),
            "the machine boots a kernel and firmware both");
    command_line_.assign(reinterpret_cast<const char*>(command_line.data()), command_line.size());
    initrd_.assign(initrd.begin(), initrd.end());
    // Where the machine places what it places itself follows from those,
    // as it did when they were given; and everything else must fit below
    // it, as it had to then, so that a reset can load it all again.
    try {
        layout_ = plan(initrd_.size(), command_line_);
    } catch (const Error&) {
        snapshot::refuse("the initrd or the device tree does not fit in RAM");
    }
    const u64 available = layout_.images_end - platform::ram_base;
    const auto fits = [&](u64 address, u64 size) {
        return address >= platform::ram_base && size <= available &&
               address - platform::ram_base <= available - size;
    };
    if (has_kernel) {
        KernelImage image;
        try {
            image = parse_kernel(kernel);
        } catch (const Error&) {
            snapshot::refuse("the kernel is not one");
        }
        require(image.load_offset <= bus_.ram_size() &&
                    fits(platform::ram_base + image.load_offset, image.memory_size),
                "the kernel does not fit in RAM");
        kernel_ = Kernel{std::vector<u8>(kernel.begin(), kernel.end()),
                         platform::ram_base + image.load_offset, image.memory_size};
    } else {
        require(kernel.empty(), "there is a kernel and there is not");
    }
    if (has_elf_entry) {
        elf_entry_ = elf_entry;
    }
    if (has_explicit_entry) {
        explicit_entry_ = explicit_entry;
    }
    const u32 image_count = own.word();
    for (u32 index = 0; index < image_count; ++index) {
        Image image;
        image.address = own.quad();
        image.zero_tail = own.quad();
        const std::span<const u8> bytes = own.counted();
        require(image.zero_tail <= available && bytes.size() <= available - image.zero_tail &&
                    fits(image.address, bytes.size() + image.zero_tail),
                "an image does not fit in RAM");
        image.bytes.assign(bytes.begin(), bytes.end());
        images_.push_back(std::move(image));
    }
    own.done();

    for (Hart& hart : harts_) {
        SnapshotReader section = in.section(snapshot::hart);
        hart.set_sbi(kernel_ ? &sbi_ : nullptr);
        hart.load(section);
        section.done();
    }
    const auto load_device = [&](u32 tag, Device& device) {
        SnapshotReader section = in.section(tag);
        device.load(section);
        section.done();
    };
    load_device(snapshot::plic, plic_);
    load_device(snapshot::uart, uart_);
    load_device(snapshot::power, power_);
    require(power_.hart() < harts_.size(), "the power device was asked by no hart");
    for (u32 slot = 0; slot < disks_.size(); ++slot) {
        load_device(snapshot::virtio, *virtio_[slot]);
    }

    // RAM is zeroes, and what the snapshot holds of it goes in. The device
    // tree and the images are in there as the guest left them.
    while (in.peek_tag() == snapshot::ram) {
        SnapshotReader section = in.section(snapshot::ram);
        bus_.load_ram(section);
        section.done();
    }
    in.section(snapshot::end).done();
    in.done();

    // What the devices posted to the harts as they were loaded says nothing
    // new: the harts look at their lines when they next run.
    for (Hart& hart : harts_) {
        hart.posted.store(0, std::memory_order_seq_cst);
    }
    state_ = state == state_fresh         ? State::fresh
             : state == state_powered_off ? State::powered_off
                                          : State::running;
}

} // namespace mym
