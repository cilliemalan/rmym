// Kernel boot: loading a kernel, the state it is entered in, and the SBI that
// answers its calls (BEH-BOOT-007 to 009, BEH-SBI). The kernels here are a
// boot image header and a few instruction words; the Linux boot test in
// tests/guest/linux boots a real one.

#include "core/error.hpp"
#include "core/version.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using namespace rv;
using mym::ErrorCode;
using mym::Hart;
using mym::i64;
using mym::Machine;
using mym::MachineConfig;
using mym::StopReason;
using mym::u32;
using mym::u64;
using mym::u8;
using mymtest::ram_base;

namespace {

namespace csr = mym::csr;
namespace trace = mym::trace;

#define EXPECT_MYM_ERROR(statement, expected_code)                                                 \
    try {                                                                                          \
        statement;                                                                                 \
        ADD_FAILURE() << "expected an error";                                                      \
    } catch (const mym::Error& error) {                                                            \
        EXPECT_EQ(error.code(), expected_code);                                                    \
    }

/// Where a Linux kernel asks to be: 2 MiB above the start of RAM.
constexpr u64 kernel_offset = 0x20'0000;
constexpr u64 kernel_base = ram_base + kernel_offset;
constexpr std::size_t header_size = mymtest::kernel_header_size;
/// The kernel's first instruction after its header.
constexpr u64 kernel_code = kernel_base + header_size;

// SBI extensions and errors.
constexpr u64 base = 0x10;
constexpr u64 timer = 0x5449'4d45;
constexpr u64 reset = 0x5352'5354;
constexpr u64 console = 0x4442'434e;
constexpr i64 not_supported = -2;
constexpr i64 invalid_parameter = -3;

/// A kernel where Linux asks to be.
std::vector<u8> kernel_image(std::initializer_list<u32> code, u64 load_offset = kernel_offset,
                             u64 image_size = 0, u64 flags = 0) {
    return mymtest::kernel_image(code, load_offset, image_size, flags);
}

/// Room for a kernel where Linux puts it.
MachineConfig kernel_config() {
    MachineConfig config;
    config.ram_mib = 4;
    return config;
}

struct Returned {
    i64 error;
    u64 value;
};

/// A machine in kernel boot whose kernel is nothing but environment calls,
/// so that a test makes an SBI call by setting the argument registers and
/// stepping once.
struct KernelMachine {
    KernelMachine() : KernelMachine(kernel_config()) {}
    explicit KernelMachine(const MachineConfig& config) : machine(config), hart(machine.hart(0)) {
        machine.load_kernel(
            kernel_image({rv::ecall, rv::ecall, rv::ecall, rv::ecall, rv::ecall, rv::ecall,
                          rv::ecall, rv::ecall, rv::ecall, rv::ecall, rv::ecall, rv::ecall,
                          rv::ecall, rv::ecall, rv::ecall, rv::ecall, rv::ecall, rv::ecall,
                          rv::ecall, rv::ecall, rv::ecall, rv::ecall, rv::ecall, rv::ecall}));
        machine.step(0); // over the header
        EXPECT_EQ(hart.pc, kernel_code);
    }

    mym::RunResult call_and_stop(u64 extension, u64 function, u64 arg0 = 0, u64 arg1 = 0,
                                 u64 arg2 = 0) {
        hart.x[a7] = extension;
        hart.x[a6] = function;
        hart.x[a0] = arg0;
        hart.x[a1] = arg1;
        hart.x[a2] = arg2;
        return machine.step(0);
    }

    Returned call(u64 extension, u64 function, u64 arg0 = 0, u64 arg1 = 0, u64 arg2 = 0) {
        call_and_stop(extension, function, arg0, arg1, arg2);
        return Returned{static_cast<i64>(hart.x[a0]), hart.x[a1]};
    }

    std::string uart_output() {
        std::string text(64, '\0');
        text.resize(machine.uart_read(reinterpret_cast<u8*>(text.data()), text.size()));
        return text;
    }

    Machine machine;
    Hart& hart;
};

std::vector<u8> bytes_of(const char* text) {
    return std::vector<u8>(text, text + std::strlen(text));
}

} // namespace

// BEH-BOOT-007, BEH-BOOT-008: the kernel is placed where its header asks, and
// entered in S-mode in the state firmware would have left.
TEST(KernelBoot, EntersTheKernelInSupervisorMode) {
    Machine machine(kernel_config());
    EXPECT_FALSE(machine.kernel_boot());
    const std::vector<u8> kernel = kernel_image({
        lui(t2, 0x10000), // the UART
        li(t1, 'k'),
        sb(t1, t2, 0),
        csrr(s0, csr::time),
        sd(t1, sp, 0),
        spin(),
    });
    machine.load_kernel(kernel);
    EXPECT_TRUE(machine.kernel_boot());
    Hart& hart = machine.hart(0);

    std::vector<u8> placed(kernel.size());
    machine.read_memory(kernel_base, placed);
    EXPECT_EQ(placed, kernel);

    EXPECT_EQ(hart.pc, kernel_base);
    EXPECT_EQ(hart.privilege, mym::privilege::supervisor);
    EXPECT_EQ(hart.x[a0], 0u) << "a0 holds the hart id";
    EXPECT_EQ(hart.x[a1], machine.device_tree_address());
    for (unsigned number = 1; number < 32; ++number) {
        if (number != a0 && number != a1) {
            EXPECT_EQ(hart.x[number], 0u) << number;
        }
    }

    // What S-mode sees.
    EXPECT_EQ(machine.read_csr(0, csr::satp), 0u);
    const u64 sstatus = machine.read_csr(0, csr::sstatus);
    EXPECT_EQ(sstatus & mym::mstatus::sie, 0u) << "interrupts are off";
    EXPECT_EQ(sstatus & mym::mstatus::fs, mym::mstatus::fs) << "floating point is on";
    EXPECT_EQ(machine.read_csr(0, csr::sie), 0u);
    EXPECT_EQ(machine.read_csr(0, csr::stvec), kernel_base);
    EXPECT_EQ(machine.read_csr(0, csr::scounteren), 2u) << "U-mode may read time";
    EXPECT_EQ(machine.read_csr(0, csr::sscratch), 0u);
    EXPECT_EQ(machine.read_csr(0, csr::stimecmp), 0u);

    // What firmware would have set for it. Every exception that can be
    // delegated is, except the environment call that is the SBI's.
    EXPECT_EQ(machine.read_csr(0, csr::medeleg), 0x4b1feu);
    EXPECT_EQ(machine.read_csr(0, csr::mideleg), 0x222u);
    EXPECT_EQ(machine.read_csr(0, csr::mcounteren), 0xffff'ffffu);
    EXPECT_EQ(machine.read_csr(0, csr::menvcfg), 0x8000'0000'0000'00f0u);
    EXPECT_EQ(machine.read_csr(0, csr::pmpcfg0), 0x1fu);
    EXPECT_EQ(machine.read_csr(0, csr::pmpaddr0), (u64{1} << 54) - 1);
    EXPECT_EQ(machine.read_csr(0, csr::mie), 0u);
    EXPECT_EQ(machine.read_csr(0, csr::mip) & mym::interrupt::machine, 0u)
        << "no interrupt for M-mode is pending";
    EXPECT_EQ(machine.read_csr(0, csr::mstatus) &
                  (mym::mstatus::tvm | mym::mstatus::tw | mym::mstatus::tsr | mym::mstatus::mie),
              0u);

    // And it is enough: the kernel reaches a device, reads the time and
    // writes RAM without a trap.
    hart.x[sp] = kernel_base + 0x1000;
    for (int step = 0; step < 7; ++step) {
        machine.step(0);
    }
    u8 byte = 0;
    EXPECT_EQ(machine.uart_read(&byte, 1), 1u);
    EXPECT_EQ(byte, 'k');
    EXPECT_EQ(hart.privilege, mym::privilege::supervisor);
    EXPECT_EQ(machine.read_csr(0, csr::scause), 0u);
    EXPECT_EQ(hart.pc, kernel_code + 20) << "at the spin";

    // A reset returns to the same state.
    machine.reset();
    EXPECT_EQ(hart.pc, kernel_base);
    EXPECT_EQ(hart.privilege, mym::privilege::supervisor);
    EXPECT_EQ(machine.read_csr(0, csr::medeleg), 0x4b1feu);
}

// BEH-BOOT-007, INT-OP-002: what is not a kernel, or does not fit, is refused
// and changes nothing.
TEST(KernelBoot, RefusesWhatIsNotAKernel) {
    Machine machine(kernel_config());
    const std::vector<u8> good = kernel_image({spin()});

    std::vector<u8> truncated(good.begin(), good.begin() + header_size - 1);
    EXPECT_MYM_ERROR(machine.load_kernel(truncated), ErrorCode::invalid_image);
    EXPECT_MYM_ERROR(machine.load_kernel({}), ErrorCode::invalid_image);
    std::vector<u8> unmarked = good;
    unmarked[56] = 'X';
    EXPECT_MYM_ERROR(machine.load_kernel(unmarked), ErrorCode::invalid_image);
    EXPECT_MYM_ERROR(machine.load_kernel(kernel_image({spin()}, kernel_offset, 0, 1)),
                     ErrorCode::invalid_image); // big-endian

    // The header's word on where the kernel goes and how much it needs is
    // checked against RAM.
    const u64 ram_size = 4 * mym::platform::mib;
    for (const u64 offset : {ram_size, ram_size - 32, ~u64{0}, ~u64{0} - ram_base + 1}) {
        EXPECT_MYM_ERROR(machine.load_kernel(kernel_image({spin()}, offset)),
                         ErrorCode::invalid_image);
    }
    const u64 room = machine.images_end() - kernel_base;
    EXPECT_MYM_ERROR(machine.load_kernel(kernel_image({spin()}, kernel_offset, room + 1)),
                     ErrorCode::invalid_image); // its memory would reach the device tree
    EXPECT_MYM_ERROR(machine.load_kernel(kernel_image({spin()}, kernel_offset, ~u64{0})),
                     ErrorCode::invalid_image);

    EXPECT_FALSE(machine.kernel_boot());
    EXPECT_EQ(machine.hart(0).pc, ram_base);
    EXPECT_EQ(machine.hart(0).privilege, mym::privilege::machine);

    EXPECT_NO_THROW(machine.load_kernel(kernel_image({spin()}, kernel_offset, room)));
}

// BEH-BOOT-007, BEH-BOOT-006: a machine boots firmware or a
// kernel, never both, and the kernel's memory is kept clear of everything
// else that is loaded.
TEST(KernelBoot, IsNotMixedWithFirmwareBoot) {
    const std::vector<u8> bytes = {1, 2, 3, 4};
    {
        Machine firmware(kernel_config());
        firmware.set_entry(ram_base + 8);
        EXPECT_MYM_ERROR(firmware.load_kernel(kernel_image({spin()})), ErrorCode::invalid_state);
        EXPECT_FALSE(firmware.kernel_boot());
        EXPECT_EQ(firmware.hart(0).pc, ram_base + 8);
    }

    Machine machine(kernel_config());
    machine.load_raw(ram_base + 0x1000, bytes);
    // Not on an image that is already there.
    EXPECT_MYM_ERROR(machine.load_kernel(kernel_image({spin()}, 0x1000)), ErrorCode::invalid_image);
    // 64 KiB of memory, of which the file is the first bytes.
    machine.load_kernel(kernel_image({spin()}, kernel_offset, 0x1'0000));
    EXPECT_MYM_ERROR(machine.load_elf(bytes), ErrorCode::invalid_state);
    EXPECT_MYM_ERROR(machine.set_entry(ram_base), ErrorCode::invalid_state);

    // Raw images are allowed beside the kernel, not in its memory.
    EXPECT_MYM_ERROR(machine.load_raw(kernel_base + 0xfffe, bytes), ErrorCode::invalid_image);
    EXPECT_MYM_ERROR(machine.load_raw(kernel_base - 2, bytes), ErrorCode::invalid_image);
    EXPECT_NO_THROW(machine.load_raw(kernel_base + 0x1'0000, bytes));
    EXPECT_NO_THROW(machine.load_raw(kernel_base - 4, bytes));
    u8 read[4];
    machine.read_memory(ram_base + 0x1000, read);
    EXPECT_EQ(read[2], 3) << "images are kept through the loading of a kernel";

    // Nor may the initrd be put there, nor the kernel where the initrd is.
    const u64 room = machine.images_end() - (kernel_base + 0x1'0004);
    EXPECT_MYM_ERROR(machine.load_initrd(std::vector<u8>(room + 1)), ErrorCode::invalid_image);
    machine.load_initrd(std::vector<u8>(0x3000, u8{9}));
    EXPECT_MYM_ERROR(machine.load_kernel(kernel_image({spin()}, kernel_offset,
                                                      machine.initrd_address() - kernel_base + 1)),
                     ErrorCode::invalid_image);
    EXPECT_TRUE(machine.kernel_boot());

    // Another kernel replaces the first.
    machine.load_kernel(kernel_image({nop(), spin()}, kernel_offset + 0x2'0000));
    EXPECT_EQ(machine.hart(0).pc, kernel_base + 0x2'0000);
    u8 old[4];
    machine.read_memory(kernel_base, old);
    EXPECT_TRUE(std::all_of(old, old + 4, [](u8 byte) { return byte == 0; }));

    machine.run(1);
    EXPECT_MYM_ERROR(machine.load_kernel(kernel_image({spin()})), ErrorCode::invalid_state);
}

// BEH-BOOT-007, BEH-SBI-005, BEH-SBI-006: a whole kernel boot, from the
// kernel's first instruction to the shutdown it asks the SBI for.
TEST(KernelBoot, RunsAKernelToItsShutdown) {
    Machine machine(mymtest::small_config());
    machine.load_kernel(mymtest::greeting_kernel(0x1000));
    const mym::RunResult result = machine.run(10);
    EXPECT_EQ(result.reason, StopReason::power_off);
    EXPECT_EQ(result.exit_code, 0u);
    u8 byte = 0;
    EXPECT_EQ(machine.uart_read(&byte, 1), 1u);
    EXPECT_EQ(byte, 'K');
}

// BEH-BOOT-009: with no M-mode software, a trap that S-mode was not given
// ends the slice with a fatal error, and the M-mode trap CSRs say what it was.
TEST(KernelBoot, ATrapThatReachesMachineModeIsFatal) {
    KernelMachine m;
    // Nothing the kernel can do gets one there. The frontend can: a machine
    // timer interrupt, enabled and due.
    m.machine.write_csr(0, csr::mie, mym::interrupt::mti);
    m.hart.mtimecmp = 0;
    const mym::RunResult result = m.machine.run(10);
    EXPECT_EQ(result.reason, StopReason::fatal_error);
    EXPECT_EQ(m.machine.read_csr(0, csr::mcause),
              mym::cause::interrupt_flag | mym::interrupt::machine_timer);
    EXPECT_EQ(m.machine.read_csr(0, csr::mepc), kernel_code);
    EXPECT_MYM_ERROR(m.machine.run(1), ErrorCode::invalid_state);
}

// BEH-SBI-001, BEH-BOOT-004: in firmware boot there is no SBI. An environment
// call from S-mode traps, as the architecture says, to the guest's firmware.
TEST(Sbi, IsAbsentFromFirmwareBoot) {
    mymtest::TestMachine m({rv::ecall});
    // Open memory to S-mode, as firmware does before it enters a kernel.
    m.machine.write_csr(0, csr::pmpaddr0, ~u64{0});
    m.machine.write_csr(0, csr::pmpcfg0, 0x1f);
    m.enter(mym::privilege::supervisor);
    m.hart.x[a7] = base;
    m.step();
    EXPECT_EQ(m.hart.privilege, mym::privilege::machine);
    EXPECT_EQ(m.machine.read_csr(0, csr::mcause), mym::cause::supervisor_ecall);
    EXPECT_EQ(m.hart.x[a7], base);
}

// BEH-SBI-001: a call is one retired instruction that changes a0 and a1 and
// nothing else.
TEST(Sbi, ACallIsOneRetiredInstruction) {
    KernelMachine m;
    for (unsigned number = 1; number < 32; ++number) {
        m.hart.x[number] = 0x1000 + number;
    }
    const u64 clock = m.hart.clock;
    const u64 retired = m.hart.retired();
    m.hart.x[a7] = base;
    m.hart.x[a6] = 1;
    m.machine.step(0);
    EXPECT_EQ(m.hart.x[a0], 0u);
    EXPECT_EQ(m.hart.x[a1], 0x6d796du);
    EXPECT_EQ(m.hart.clock, clock + 1);
    EXPECT_EQ(m.hart.retired(), retired + 1);
    EXPECT_EQ(m.hart.pc, kernel_code + 4);
    EXPECT_EQ(m.hart.privilege, mym::privilege::supervisor);
    EXPECT_EQ(m.machine.read_csr(0, csr::scause), 0u);
    EXPECT_EQ(m.machine.read_csr(0, csr::mcause), 0u);
    for (unsigned number = 1; number < 32; ++number) {
        if (number != a0 && number != a1 && number != a6 && number != a7) {
            EXPECT_EQ(m.hart.x[number], 0x1000 + number) << number;
        }
    }
    EXPECT_EQ(m.hart.x[a6], 1u);
    EXPECT_EQ(m.hart.x[a7], base);
}

// BEH-SBI-001, BEH-ATOM-003: firmware would have taken a trap to answer the
// call, so no reservation survives one.
TEST(Sbi, ACallClearsTheReservation) {
    Machine machine(kernel_config());
    const u32 lr_d = amo(0x02, 3, s1, t0, 0);
    const u32 sc_d = amo(0x03, 3, s1, t0, t1);
    machine.load_kernel(kernel_image({lr_d, sc_d, lr_d, rv::ecall, sc_d}));
    Hart& hart = machine.hart(0);
    hart.x[t0] = kernel_base + 0x800;
    hart.x[a7] = base;
    machine.step(0);
    machine.step(0);
    machine.step(0);
    EXPECT_EQ(hart.x[s1], 0u) << "a store-conditional straight after its load succeeds";
    machine.step(0);
    EXPECT_TRUE(hart.reservation_valid);
    machine.step(0);
    EXPECT_FALSE(hart.reservation_valid);
    machine.step(0);
    EXPECT_NE(hart.x[s1], 0u) << "but not after an SBI call";
}

// BEH-SBI-002: the base extension.
TEST(Sbi, BaseExtensionSaysWhatThereIs) {
    KernelMachine m;
    Returned returned = m.call(base, 0);
    EXPECT_EQ(returned.error, 0);
    EXPECT_EQ(returned.value, u64{2} << 24) << "specification version 2.0";
    returned = m.call(base, 1);
    EXPECT_EQ(returned.value, 0x6d796du) << "the implementation: mym";
    returned = m.call(base, 2);
    EXPECT_EQ(returned.error, 0);
    EXPECT_EQ(returned.value, mym::version_number());

    // Among them what several harts need: IPI, remote fence and hart state
    // management.
    for (const u64 present :
         {base, timer, reset, console, u64{0x735049}, u64{0x52464e43}, u64{0x48534d}}) {
        returned = m.call(base, 3, present);
        EXPECT_EQ(returned.error, 0);
        EXPECT_EQ(returned.value, 1u) << std::hex << present;
    }
    // Performance monitoring, firmware features, a legacy call, and nothing
    // at all.
    for (const u64 absent :
         {u64{0x504d55}, u64{0x46574654}, u64{1}, u64{0x1234'5678}, base | (u64{1} << 32)}) {
        returned = m.call(base, 3, absent);
        EXPECT_EQ(returned.error, 0);
        EXPECT_EQ(returned.value, 0u) << std::hex << absent;
    }

    for (const auto& [function, address] :
         {std::pair{u64{4}, csr::mvendorid}, {u64{5}, csr::marchid}, {u64{6}, csr::mimpid}}) {
        returned = m.call(base, function);
        EXPECT_EQ(returned.error, 0);
        EXPECT_EQ(returned.value, m.machine.read_csr(0, address));
    }
}

// BEH-SBI-003: what is not implemented says so, and does nothing.
TEST(Sbi, AnswersNotSupportedForEverythingElse) {
    KernelMachine m;
    const std::pair<u64, u64> calls[] = {
        {0x735049, 1},   // functions the IPI, remote fence and hart
        {0x52464e43, 3}, // state extensions lack: the remote fences
        {0x52464e43, 6}, // are the hypervisor's
        {0x48534d, 4},
        {0x46574654, 0},            // set a firmware feature
        {0x504d55, 0},              // performance monitoring
        {1, 0},                     // legacy console putchar
        {0, 0},                     // legacy set timer
        {8, 0},                     // legacy shutdown
        {0xdead'beef, 3},           // nothing
        {base | (u64{1} << 40), 0}, // the base extension's number is not this
        {base, 7},                  // functions the implemented extensions lack
        {timer, 1},
        {reset, 1},
        {console, 3},
    };
    for (const auto& [extension, function] : calls) {
        const Returned returned = m.call(extension, function, 0x55, 0x66);
        EXPECT_EQ(returned.error, not_supported) << std::hex << extension << " " << function;
        EXPECT_EQ(returned.value, 0u);
    }
    EXPECT_EQ(m.uart_output(), "");
    EXPECT_EQ(m.hart.privilege, mym::privilege::supervisor);
}

// BEH-SBI-004: the timer extension sets the supervisor timer, whose interrupt
// is pending exactly while the time has reached it.
TEST(Sbi, TimerSetsTheSupervisorTimer) {
    MachineConfig config = kernel_config();
    config.instructions_per_tick = 1;
    KernelMachine m(config);
    constexpr u64 stip = mym::interrupt::sti;

    Returned returned = m.call(timer, 0, ~u64{0});
    EXPECT_EQ(returned.error, 0);
    EXPECT_EQ(returned.value, 0u);
    EXPECT_EQ(m.machine.read_csr(0, csr::sip) & stip, 0u) << "a timer far off is not pending";

    returned = m.call(timer, 0, m.hart.mtime());
    EXPECT_EQ(returned.error, 0);
    EXPECT_NE(m.machine.read_csr(0, csr::sip) & stip, 0u) << "a timer that is due is";

    // Set a few ticks ahead and enabled, it interrupts the kernel then.
    const u64 handler = kernel_base + 0x800;
    m.machine.write_memory(handler, mymtest::bytes_of({spin()}));
    m.machine.write_csr(0, csr::stvec, handler);
    const u64 deadline = m.hart.mtime() + 5;
    returned = m.call(timer, 0, deadline);
    EXPECT_EQ(m.machine.read_csr(0, csr::sip) & stip, 0u);
    m.machine.write_csr(0, csr::sie, stip);
    m.machine.write_csr(0, csr::sstatus, m.machine.read_csr(0, csr::sstatus) | mym::mstatus::sie);
    m.hart.x[a7] = 0xdead; // the calls it makes meanwhile do nothing
    m.machine.run(20);
    EXPECT_EQ(m.hart.pc, handler);
    EXPECT_EQ(m.machine.read_csr(0, csr::scause),
              mym::cause::interrupt_flag | mym::interrupt::supervisor_timer);
    EXPECT_GE(m.hart.mtime(), deadline);
    EXPECT_EQ(m.hart.privilege, mym::privilege::supervisor);
}

// BEH-SBI-005: shutdown and reboot are the power device's power-off and reset.
TEST(Sbi, SystemResetPowersOffOrResets) {
    {
        KernelMachine m;
        const mym::RunResult result = m.call_and_stop(reset, 0, 0, 0);
        EXPECT_EQ(result.reason, StopReason::power_off);
        EXPECT_EQ(result.exit_code, 0u);
        EXPECT_MYM_ERROR(m.machine.run(1), ErrorCode::invalid_state);
    }
    {
        KernelMachine m;
        const mym::RunResult result = m.call_and_stop(reset, 0, 0, 1);
        EXPECT_EQ(result.reason, StopReason::power_off);
        EXPECT_EQ(result.exit_code, 1u) << "a shutdown for a system failure";
    }
    for (const u64 type : {u64{1}, u64{2}}) { // cold and warm reboot
        KernelMachine m;
        const mym::RunResult result = m.call_and_stop(reset, 0, type, 0);
        EXPECT_EQ(result.reason, StopReason::reset);
        EXPECT_EQ(m.hart.pc, kernel_base) << "back at the kernel's first instruction";
        EXPECT_EQ(m.hart.privilege, mym::privilege::supervisor);
        EXPECT_EQ(m.hart.x[a7], 0u);
        EXPECT_EQ(m.hart.clock, 0u);
    }
    {
        KernelMachine m;
        Returned returned = m.call(reset, 0, 3, 0);
        EXPECT_EQ(returned.error, invalid_parameter) << "no such type of reset";
        returned = m.call(reset, 0, 0, 2);
        EXPECT_EQ(returned.error, invalid_parameter) << "no such reason";
        returned = m.call(reset, 0, 0xf000'0000, 0);
        EXPECT_EQ(returned.error, invalid_parameter) << "a vendor's type";
        EXPECT_EQ(m.call_and_stop(base, 0).reason, StopReason::breakpoint) << "still running";
    }
}

// BEH-SBI-006: the debug console is the UART's two streams, reached through
// guest physical memory, which is checked.
TEST(Sbi, DebugConsoleIsTheUart) {
    KernelMachine m;
    const u64 buffer = kernel_base + 0x1000;
    m.machine.write_memory(buffer, bytes_of("hello, console"));

    Returned returned = m.call(console, 0, 5, buffer);
    EXPECT_EQ(returned.error, 0);
    EXPECT_EQ(returned.value, 5u);
    returned = m.call(console, 2, '!' | 0x100); // one byte: the low eight bits
    EXPECT_EQ(returned.error, 0);
    EXPECT_EQ(returned.value, 0u);
    returned = m.call(console, 0, 0, buffer);
    EXPECT_EQ(returned.error, 0);
    EXPECT_EQ(returned.value, 0u) << "nothing to write";
    EXPECT_EQ(m.uart_output(), "hello!");

    // A call moves a page at most, and says how much it moved.
    returned = m.call(console, 0, 3 * mym::platform::page_size, buffer);
    EXPECT_EQ(returned.error, 0);
    EXPECT_EQ(returned.value, mym::platform::page_size);
    std::vector<u8> drained(2 * mym::platform::page_size);
    EXPECT_EQ(m.machine.uart_read(drained.data(), drained.size()), mym::platform::page_size);

    // Reading takes what the frontend has supplied, without waiting.
    const u64 input = kernel_base + 0x3000;
    returned = m.call(console, 1, 8, input);
    EXPECT_EQ(returned.error, 0);
    EXPECT_EQ(returned.value, 0u);
    m.machine.uart_write(bytes_of("abcde"));
    returned = m.call(console, 1, 3, input);
    EXPECT_EQ(returned.value, 3u);
    returned = m.call(console, 1, 8, input + 3);
    EXPECT_EQ(returned.value, 2u);
    returned = m.call(console, 1, 8, input + 5);
    EXPECT_EQ(returned.value, 0u);
    u8 read[6] = {};
    m.machine.read_memory(input, read);
    EXPECT_EQ(std::string(read, read + 6), std::string("abcde\0", 6));

    // Memory that is not wholly RAM is refused, for either direction.
    const u64 ram_end = ram_base + 4 * mym::platform::mib;
    for (const u64 function : {u64{0}, u64{1}}) {
        for (const auto& [address, length] :
             {std::pair{u64{0x1000'0000}, u64{1}}, // the UART itself
              {ram_base - 1, u64{2}},
              {ram_end - 2, u64{3}},
              {u64{0}, u64{4}},
              {~u64{0}, u64{2}}}) {
            returned = m.call(console, function, length, address);
            EXPECT_EQ(returned.error, invalid_parameter) << std::hex << address;
        }
        returned = m.call(console, function, 4, buffer, 1);
        EXPECT_EQ(returned.error, invalid_parameter) << "an address above 64 bits";
    }
    EXPECT_EQ(m.uart_output(), "");
}

// INT-DBG-004, BEH-SBI-001: in the trace a call is a retired `ecall` with the
// registers it changed, and the memory a console read wrote, which is
// reported at its physical address.
TEST(Sbi, ACallIsARetiredInstructionInTheTrace) {
    KernelMachine m;
    const u64 input = kernel_base + 0x3000;
    m.machine.uart_write(bytes_of("0123456789"));
    m.machine.set_trace(true);
    m.call(console, 1, 16, input);

    std::vector<u8> record(trace::max_record_size);
    const std::size_t size = m.machine.trace_read(record.data(), record.size());
    ASSERT_EQ(size, trace::header_size + 4 * trace::change_size);
    EXPECT_EQ(mym::load_le<u32>(record.data()), size) << "one record";
    EXPECT_EQ(record[4], trace::retired);
    EXPECT_EQ(record[5], mym::privilege::supervisor);
    EXPECT_EQ(mym::load_le<u64>(record.data() + 8), kernel_code);
    EXPECT_EQ(mym::load_le<u32>(record.data() + 16), rv::ecall);

    struct Expected {
        u8 kind;
        u8 size;
        u32 number;
        u64 address;
        u64 value;
    };
    const Expected expected[] = {
        {trace::integer_register, 8, a0, 0, 0},
        {trace::integer_register, 8, a1, 0, 10},
        {trace::memory, 8, 0, input, 0x3736'3534'3332'3130},
        {trace::memory, 2, 0, input + 8, 0x3938},
    };
    for (std::size_t index = 0; index < std::size(expected); ++index) {
        const u8* const change = record.data() + trace::header_size + index * trace::change_size;
        EXPECT_EQ(change[0], expected[index].kind) << index;
        EXPECT_EQ(change[1], expected[index].size) << index;
        EXPECT_EQ(mym::load_le<mym::u16>(change + 2), expected[index].number) << index;
        EXPECT_EQ(mym::load_le<u64>(change + 8), expected[index].address) << index;
        EXPECT_EQ(mym::load_le<u64>(change + 16), expected[index].value) << index;
    }
}

// BEH-SBI-007, VER-TIER-001: the SBI has no state of its own. Two machines
// given the same kernel and the same calls have the same digest, and what a
// call changed is in it.
TEST(Sbi, KeepsNoStateOfItsOwn) {
    KernelMachine first;
    KernelMachine second;
    EXPECT_EQ(first.machine.digest(true), second.machine.digest(true));
    const u64 before = first.machine.digest(true);
    for (KernelMachine* const m : {&first, &second}) {
        m->call(timer, 0, 12345);
        m->call(console, 2, 'x');
        m->call(base, 3, console);
    }
    EXPECT_NE(first.machine.digest(true), before);
    EXPECT_EQ(first.machine.digest(true), second.machine.digest(true));
    second.call(timer, 0, 12346);
    EXPECT_NE(first.machine.digest(true), second.machine.digest(true));
}
