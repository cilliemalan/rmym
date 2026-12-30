// The C API: every function's success path and each documented failure
// (VER-UNIT-003, INT-C-004).

#include <mym/mym.h>

#include "guest_code.hpp"
#include "temp_file.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

// Defined in header_c99_test.c.
extern "C" mym_status create_and_destroy_from_c(void);

namespace {

using namespace rv;
using mymtest::bytes_of;

constexpr uint64_t ram_base = 0x8000'0000;

/// Owns a machine created with a small RAM.
struct CMachine {
    CMachine() {
        mym_machine_config config;
        mym_machine_config_init(&config);
        config.ram_mib = 1;
        EXPECT_EQ(mym_machine_create(&config, &machine), MYM_OK);
    }
    ~CMachine() { mym_machine_destroy(machine); }
    CMachine(const CMachine&) = delete;
    CMachine& operator=(const CMachine&) = delete;

    void load(std::initializer_list<mym::u32> words) const {
        const std::vector<mym::u8> bytes = bytes_of(words);
        ASSERT_EQ(mym_machine_load_raw(machine, ram_base, bytes.data(), bytes.size()), MYM_OK);
    }

    mym_machine* machine = nullptr;
};

} // namespace

TEST(CApi, VersionMatchesProjectVersion) {
    EXPECT_STREQ(mym_version(), MYM_EXPECTED_VERSION);
}

TEST(CApi, DescribesStatuses) {
    EXPECT_STREQ(mym_status_string(MYM_OK), "ok");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_INVALID_ARGUMENT), "invalid argument");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_OUT_OF_MEMORY), "out of memory");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_INTERNAL), "internal error");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_INVALID_STATE), "invalid state");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_UNSUPPORTED), "unsupported");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_INVALID_IMAGE), "invalid image");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_NOT_MAPPED), "address not mapped");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_INVALID_SNAPSHOT), "invalid snapshot");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_HOST_FAILURE), "host failure");
    EXPECT_STREQ(mym_status_string(MYM_ERROR_DISK_MISMATCH), "disk mismatch");
}

TEST(CApi, DescribesUnknownStatus) {
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): deliberate.
    const auto unknown = static_cast<mym_status>(999);
    EXPECT_STREQ(mym_status_string(unknown), "unknown status");
}

// INT-C-004: status values are part of the ABI.
TEST(CApi, StatusAndStopReasonValuesAreStable) {
    EXPECT_EQ(MYM_OK, 0);
    EXPECT_EQ(MYM_ERROR_INVALID_ARGUMENT, 1);
    EXPECT_EQ(MYM_ERROR_OUT_OF_MEMORY, 2);
    EXPECT_EQ(MYM_ERROR_INTERNAL, 3);
    EXPECT_EQ(MYM_ERROR_INVALID_STATE, 4);
    EXPECT_EQ(MYM_ERROR_UNSUPPORTED, 5);
    EXPECT_EQ(MYM_ERROR_INVALID_IMAGE, 6);
    EXPECT_EQ(MYM_ERROR_NOT_MAPPED, 7);
    EXPECT_EQ(MYM_ERROR_INVALID_SNAPSHOT, 8);
    EXPECT_EQ(MYM_ERROR_HOST_FAILURE, 9);
    EXPECT_EQ(MYM_ERROR_DISK_MISMATCH, 10);
    EXPECT_EQ(MYM_STOP_BUDGET_EXHAUSTED, 0);
    EXPECT_EQ(MYM_STOP_IDLE, 1);
    EXPECT_EQ(MYM_STOP_BREAKPOINT, 2);
    EXPECT_EQ(MYM_STOP_POWER_OFF, 3);
    EXPECT_EQ(MYM_STOP_RESET, 4);
    EXPECT_EQ(MYM_STOP_REQUESTED, 5);
    EXPECT_EQ(MYM_STOP_FATAL_ERROR, 6);
    EXPECT_EQ(MYM_STOP_TRACE_FULL, 7);
    EXPECT_EQ(MYM_STOP_HOST_ERROR, 8);
}

TEST(CApi, CreatesAndDestroysMachine) {
    mym_machine* machine = nullptr;
    ASSERT_EQ(mym_machine_create(nullptr, &machine), MYM_OK);
    EXPECT_NE(machine, nullptr);
    mym_machine_destroy(machine);
}

TEST(CApi, CreateRejectsNullOut) {
    EXPECT_EQ(mym_machine_create(nullptr, nullptr), MYM_ERROR_INVALID_ARGUMENT);
}

TEST(CApi, DestroyAcceptsNull) {
    mym_machine_destroy(nullptr);
}

TEST(CApi, IsUsableFromC) {
    EXPECT_EQ(create_and_destroy_from_c(), MYM_OK);
}

TEST(CApi, ConfigInitSetsDefaults) {
    mym_machine_config config;
    std::memset(&config, 0xff, sizeof(config));
    mym_machine_config_init(&config);
    EXPECT_EQ(config.struct_size, sizeof(mym_machine_config));
    EXPECT_EQ(config.hart_count, 1u);
    EXPECT_EQ(config.ram_mib, 256u);
    EXPECT_EQ(config.instructions_per_tick, 100u);
    EXPECT_EQ(config.tier_policy, MYM_TIER_AUTO);
    EXPECT_EQ(config.jit_threads, 0u);
    mym_machine_config_init(nullptr);
}

// INT-CFG-002: creation fails and creates nothing if a field is out of range.
TEST(CApi, CreateRejectsBadConfiguration) {
    static char marker;
    auto* const sentinel = reinterpret_cast<mym_machine*>(&marker);
    const auto create = [sentinel](const mym_machine_config& config) {
        mym_machine* machine = sentinel;
        const mym_status status = mym_machine_create(&config, &machine);
        EXPECT_EQ(machine, nullptr) << "*out is NULL on failure";
        return status;
    };
    mym_machine_config config;

    mym_machine_config_init(&config);
    config.ram_mib = 0;
    EXPECT_EQ(create(config), MYM_ERROR_INVALID_ARGUMENT);

    mym_machine_config_init(&config);
    config.ram_mib = 100000;
    EXPECT_EQ(create(config), MYM_ERROR_INVALID_ARGUMENT);

    mym_machine_config_init(&config);
    config.instructions_per_tick = 0;
    EXPECT_EQ(create(config), MYM_ERROR_INVALID_ARGUMENT);

    mym_machine_config_init(&config);
    config.hart_count = 0;
    EXPECT_EQ(create(config), MYM_ERROR_INVALID_ARGUMENT);

    mym_machine_config_init(&config);
    config.hart_count = 65;
    EXPECT_EQ(create(config), MYM_ERROR_INVALID_ARGUMENT);

    mym_machine_config_init(&config);
    config.tier_policy = MYM_TIER_JIT_FORCED; // INT-CFG-003: refused where there is no JIT
    if (mym::has_jit()) {
        mym_machine* machine = nullptr;
        EXPECT_EQ(mym_machine_create(&config, &machine), MYM_OK);
        mym_machine_destroy(machine);
    } else {
        EXPECT_EQ(create(config), MYM_ERROR_UNSUPPORTED);
    }

    mym_machine_config_init(&config);
    config.struct_size = 1;
    EXPECT_EQ(create(config), MYM_ERROR_INVALID_ARGUMENT);
}

// INT-CFG-001: a caller built against an older, shorter structure still works,
// and the fields it does not know take their defaults.
TEST(CApi, CreateAcceptsAShorterConfiguration) {
    mym_machine_config config;
    mym_machine_config_init(&config);
    config.ram_mib = 2;
    config.tier_policy = MYM_TIER_JIT_FORCED; // beyond the stated size: must be ignored
    config.struct_size = offsetof(mym_machine_config, tier_policy);
    mym_machine* machine = nullptr;
    ASSERT_EQ(mym_machine_create(&config, &machine), MYM_OK);
    char byte = 0;
    EXPECT_EQ(mym_machine_read_memory(machine, ram_base + 0x180000, &byte, 1), MYM_OK)
        << "2 MiB of RAM";
    mym_machine_destroy(machine);

    // A caller built against a newer, longer structure.
    mym_machine_config_init(&config);
    config.struct_size = sizeof(config) + 64;
    ASSERT_EQ(mym_machine_create(&config, &machine), MYM_OK);
    mym_machine_destroy(machine);
}

// INT-RUN-001: the stop reason, the exit code and the ticks advanced.
TEST(CApi, LoadsRunsAndReportsPowerOff) {
    const CMachine m;
    m.load({
        lui(t0, 0x100),
        lui(t1, 0x93),
        addi(t1, t1, 0x333), // fail with code 9
        sw(t1, t0, 0),
    });
    mym_run_result result;
    ASSERT_EQ(mym_machine_run(m.machine, 10, &result), MYM_OK);
    EXPECT_EQ(result.reason, MYM_STOP_POWER_OFF);
    EXPECT_EQ(result.exit_code, 9u);
    EXPECT_EQ(result.ticks, 0u);

    // BEH-RUN-003.
    result.reason = MYM_STOP_IDLE;
    EXPECT_EQ(mym_machine_run(m.machine, 10, &result), MYM_ERROR_INVALID_STATE);
    EXPECT_EQ(result.reason, MYM_STOP_BUDGET_EXHAUSTED) << "outputs are zeroed on failure";
    EXPECT_EQ(mym_machine_step(m.machine, 0, &result), MYM_ERROR_INVALID_STATE);

    ASSERT_EQ(mym_machine_reset(m.machine), MYM_OK);
    EXPECT_EQ(mym_machine_run(m.machine, 10, nullptr), MYM_OK) << "result may be NULL";
}

TEST(CApi, RunRejectsBadArguments) {
    const CMachine m;
    mym_run_result result;
    EXPECT_EQ(mym_machine_run(nullptr, 1, &result), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_run(m.machine, UINT64_MAX, &result), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_step(nullptr, 0, &result), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_step(m.machine, 1, &result), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_reset(nullptr), MYM_ERROR_INVALID_ARGUMENT);
}

TEST(CApi, RequestStopEndsTheNextSlice) {
    const CMachine m;
    m.load({spin()});
    mym_machine_request_stop(nullptr); // harmless
    mym_machine_request_stop(m.machine);
    mym_run_result result;
    ASSERT_EQ(mym_machine_run(m.machine, 10, &result), MYM_OK);
    EXPECT_EQ(result.reason, MYM_STOP_REQUESTED);
    ASSERT_EQ(mym_machine_run(m.machine, 10, &result), MYM_OK);
    EXPECT_EQ(result.reason, MYM_STOP_BUDGET_EXHAUSTED);
    EXPECT_EQ(result.ticks, 10u);
}

// INT-OP-001, INT-OP-002.
TEST(CApi, LoadRejectsBadImagesAndLateLoads) {
    const CMachine m;
    const char junk[] = "this is not an ELF file, but it is long enough to have a header....";
    EXPECT_EQ(mym_machine_load_elf(m.machine, junk, sizeof(junk)), MYM_ERROR_INVALID_IMAGE);
    EXPECT_EQ(mym_machine_load_elf(m.machine, nullptr, 0), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_load_elf(nullptr, junk, sizeof(junk)), MYM_ERROR_INVALID_ARGUMENT);

    EXPECT_EQ(mym_machine_load_raw(m.machine, 0x1000, junk, sizeof(junk)), MYM_ERROR_INVALID_IMAGE);
    EXPECT_EQ(mym_machine_load_raw(m.machine, ram_base, nullptr, 4), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_load_raw(nullptr, ram_base, junk, 4), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_load_raw(m.machine, ram_base, nullptr, 0), MYM_OK) << "empty is allowed";
    EXPECT_EQ(mym_machine_set_entry(nullptr, ram_base), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_set_entry(m.machine, ram_base + 8), MYM_OK);

    ASSERT_EQ(mym_machine_run(m.machine, 1, nullptr), MYM_OK);
    EXPECT_EQ(mym_machine_load_raw(m.machine, ram_base, junk, 4), MYM_ERROR_INVALID_STATE);
    EXPECT_EQ(mym_machine_load_elf(m.machine, junk, sizeof(junk)), MYM_ERROR_INVALID_STATE);
    EXPECT_EQ(mym_machine_set_entry(m.machine, ram_base), MYM_ERROR_INVALID_STATE);
}

// INT-OP-005: a kernel boot through the C API, and the arguments a C caller
// can get wrong.
TEST(CApi, LoadsAndBootsAKernel) {
    const CMachine m;
    const std::vector<mym::u8> kernel = mymtest::greeting_kernel(0x1000);
    EXPECT_EQ(mym_machine_load_kernel(nullptr, kernel.data(), kernel.size()),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_load_kernel(m.machine, nullptr, kernel.size()),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_load_kernel(m.machine, nullptr, 0), MYM_ERROR_INVALID_IMAGE)
        << "nothing is not a kernel";
    EXPECT_EQ(mym_machine_load_kernel(m.machine, kernel.data(), 63), MYM_ERROR_INVALID_IMAGE);

    ASSERT_EQ(mym_machine_load_kernel(m.machine, kernel.data(), kernel.size()), MYM_OK);
    ASSERT_EQ(mym_machine_load_kernel(m.machine, kernel.data(), kernel.size()), MYM_OK)
        << "another replaces the first";
    EXPECT_EQ(mym_machine_set_entry(m.machine, ram_base), MYM_ERROR_INVALID_STATE);
    EXPECT_EQ(mym_machine_load_elf(m.machine, kernel.data(), kernel.size()),
              MYM_ERROR_INVALID_STATE);
    EXPECT_EQ(mym_machine_load_raw(m.machine, ram_base + 0x1000, kernel.data(), 4),
              MYM_ERROR_INVALID_IMAGE)
        << "a raw image may not land on the kernel";
    EXPECT_EQ(mym_machine_load_raw(m.machine, ram_base, kernel.data(), 4), MYM_OK);

    uint64_t pc = 0;
    ASSERT_EQ(mym_machine_read_register(m.machine, 0, MYM_REGISTER_PC, &pc), MYM_OK);
    EXPECT_EQ(pc, ram_base + 0x1000);

    mym_run_result result;
    ASSERT_EQ(mym_machine_run(m.machine, 10, &result), MYM_OK);
    EXPECT_EQ(result.reason, MYM_STOP_POWER_OFF);
    EXPECT_EQ(result.exit_code, 0u);
    char byte = 0;
    size_t size = 0;
    ASSERT_EQ(mym_machine_uart_read(m.machine, &byte, 1, &size), MYM_OK);
    EXPECT_EQ(size, 1u);
    EXPECT_EQ(byte, 'K');
    EXPECT_EQ(mym_machine_load_kernel(m.machine, kernel.data(), kernel.size()),
              MYM_ERROR_INVALID_STATE);

    // A machine that already boots firmware takes no kernel.
    const CMachine firmware;
    ASSERT_EQ(mym_machine_set_entry(firmware.machine, ram_base + 4), MYM_OK);
    EXPECT_EQ(mym_machine_load_kernel(firmware.machine, kernel.data(), kernel.size()),
              MYM_ERROR_INVALID_STATE);
}

// INT-OP-004: the initrd and the command line, with the arguments a C caller
// can get wrong.
TEST(CApi, InitrdAndCommandLine) {
    const CMachine m;
    const unsigned char initrd[] = {1, 2, 3, 4, 5};
    EXPECT_EQ(mym_machine_load_initrd(nullptr, initrd, sizeof(initrd)), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_load_initrd(m.machine, nullptr, 4), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_load_initrd(m.machine, initrd, sizeof(initrd)), MYM_OK);
    EXPECT_EQ(mym_machine_load_initrd(m.machine, nullptr, 0), MYM_OK) << "empty removes it";
    EXPECT_EQ(mym_machine_load_initrd(m.machine, initrd, size_t{1} << 21), MYM_ERROR_INVALID_IMAGE)
        << "larger than RAM; refused before a byte is read";

    EXPECT_EQ(mym_machine_set_command_line(nullptr, "quiet"), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_set_command_line(m.machine, "quiet"), MYM_OK);
    EXPECT_EQ(mym_machine_set_command_line(m.machine, ""), MYM_OK);
    EXPECT_EQ(mym_machine_set_command_line(m.machine, nullptr), MYM_OK) << "NULL removes it";
    const std::string too_long(65537, 'x');
    EXPECT_EQ(mym_machine_set_command_line(m.machine, too_long.c_str()),
              MYM_ERROR_INVALID_ARGUMENT);

    ASSERT_EQ(mym_machine_run(m.machine, 1, nullptr), MYM_OK);
    EXPECT_EQ(mym_machine_load_initrd(m.machine, initrd, sizeof(initrd)), MYM_ERROR_INVALID_STATE);
    EXPECT_EQ(mym_machine_set_command_line(m.machine, "late"), MYM_ERROR_INVALID_STATE);
    ASSERT_EQ(mym_machine_reset(m.machine), MYM_OK);
    EXPECT_EQ(mym_machine_set_command_line(m.machine, "again"), MYM_OK);
}

// INT-DEV-001, INT-DEV-002.
TEST(CApi, UartReadAndWrite) {
    const CMachine m;
    m.load({lui(t0, 0x10000), li(t1, 'A'), sb(t1, t0, 0), lbu(a0, t0, 0), sb(a0, t0, 0), spin()});
    ASSERT_EQ(mym_machine_uart_write(m.machine, "z", 1), MYM_OK);
    ASSERT_EQ(mym_machine_run(m.machine, 1, nullptr), MYM_OK);

    char buffer[8] = {};
    size_t size = 99;
    ASSERT_EQ(mym_machine_uart_read(m.machine, buffer, 1, &size), MYM_OK);
    EXPECT_EQ(size, 1u);
    EXPECT_EQ(buffer[0], 'A');
    ASSERT_EQ(mym_machine_uart_read(m.machine, buffer, sizeof(buffer), &size), MYM_OK);
    EXPECT_EQ(size, 1u);
    EXPECT_EQ(buffer[0], 'z');
    ASSERT_EQ(mym_machine_uart_read(m.machine, nullptr, 0, &size), MYM_OK);
    EXPECT_EQ(size, 0u);

    size = 99;
    EXPECT_EQ(mym_machine_uart_read(nullptr, buffer, 1, &size), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(size, 0u);
    EXPECT_EQ(mym_machine_uart_read(m.machine, nullptr, 1, &size), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_uart_read(m.machine, buffer, 1, nullptr), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_uart_write(nullptr, "z", 1), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_uart_write(m.machine, nullptr, 1), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_uart_write(m.machine, nullptr, 0), MYM_OK);
}

TEST(CApi, RegistersAndCsrs) {
    const CMachine m;
    uint64_t value = 99;
    ASSERT_EQ(mym_machine_read_register(m.machine, 0, MYM_REGISTER_PC, &value), MYM_OK);
    EXPECT_EQ(value, ram_base);
    ASSERT_EQ(mym_machine_write_register(m.machine, 0, MYM_REGISTER_X0 + 10, 1234), MYM_OK);
    ASSERT_EQ(mym_machine_read_register(m.machine, 0, 10, &value), MYM_OK);
    EXPECT_EQ(value, 1234u);
    ASSERT_EQ(mym_machine_write_register(m.machine, 0, MYM_REGISTER_F0 + 1, 5678), MYM_OK);
    ASSERT_EQ(mym_machine_read_register(m.machine, 0, 33, &value), MYM_OK);
    EXPECT_EQ(value, 5678u);

    EXPECT_EQ(mym_machine_read_register(m.machine, 0, 65, &value), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(value, 0u);
    EXPECT_EQ(mym_machine_read_register(m.machine, 1, 0, &value), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_read_register(m.machine, 0, 0, nullptr), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_read_register(nullptr, 0, 0, &value), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_write_register(m.machine, 0, 65, 0), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_write_register(nullptr, 0, 0, 0), MYM_ERROR_INVALID_ARGUMENT);

    // INT-DBG-003: a CSR write is legalised as a guest write would be.
    ASSERT_EQ(mym_machine_write_csr(m.machine, 0, 0x341, 0x8000'0001), MYM_OK); // mepc
    ASSERT_EQ(mym_machine_read_csr(m.machine, 0, 0x341, &value), MYM_OK);
    EXPECT_EQ(value, 0x8000'0000u);
    EXPECT_EQ(mym_machine_read_csr(m.machine, 0, 0x181, &value), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(value, 0u);
    EXPECT_EQ(mym_machine_read_csr(m.machine, 0, 0x341, nullptr), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_read_csr(nullptr, 0, 0x341, &value), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_write_csr(m.machine, 0, 0xf14, 1), MYM_ERROR_INVALID_ARGUMENT)
        << "mhartid is read-only";
    EXPECT_EQ(mym_machine_write_csr(m.machine, 7, 0x341, 1), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_write_csr(nullptr, 0, 0x341, 1), MYM_ERROR_INVALID_ARGUMENT);
}

TEST(CApi, Memory) {
    const CMachine m;
    const char written[] = "hello";
    char read[sizeof(written)] = {};
    ASSERT_EQ(mym_machine_write_memory(m.machine, ram_base + 0x10, written, sizeof(written)),
              MYM_OK);
    ASSERT_EQ(mym_machine_read_memory(m.machine, ram_base + 0x10, read, sizeof(read)), MYM_OK);
    EXPECT_STREQ(read, "hello");

    EXPECT_EQ(mym_machine_read_memory(m.machine, 0x1000'0000, read, sizeof(read)),
              MYM_ERROR_INVALID_ARGUMENT)
        << "device registers are not memory";
    EXPECT_EQ(read[0], 0) << "the buffer is zeroed on failure";
    EXPECT_EQ(mym_machine_read_memory(m.machine, ram_base, nullptr, 1), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_read_memory(nullptr, ram_base, read, 1), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_write_memory(m.machine, ram_base + 0xfffff, written, 2),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_write_memory(m.machine, ram_base, nullptr, 1),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_write_memory(nullptr, ram_base, written, 1), MYM_ERROR_INVALID_ARGUMENT);
}

TEST(CApi, BreakpointsAndStep) {
    const CMachine m;
    m.load({nop(), nop(), nop(), spin()});
    ASSERT_EQ(mym_machine_add_breakpoint(m.machine, 0, ram_base + 8), MYM_OK);
    mym_run_result result;
    ASSERT_EQ(mym_machine_run(m.machine, 10, &result), MYM_OK);
    EXPECT_EQ(result.reason, MYM_STOP_BREAKPOINT);
    EXPECT_EQ(result.hart, 0u);

    ASSERT_EQ(mym_machine_step(m.machine, 0, &result), MYM_OK);
    EXPECT_EQ(result.reason, MYM_STOP_BREAKPOINT);
    uint64_t pc = 0;
    ASSERT_EQ(mym_machine_read_register(m.machine, 0, MYM_REGISTER_PC, &pc), MYM_OK);
    EXPECT_EQ(pc, ram_base + 12);
    EXPECT_EQ(mym_machine_step(m.machine, 0, nullptr), MYM_OK);

    EXPECT_EQ(mym_machine_remove_breakpoint(m.machine, 0, ram_base + 8), MYM_OK);
    EXPECT_EQ(mym_machine_remove_breakpoint(m.machine, 0, ram_base + 8),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_add_breakpoint(m.machine, 1, ram_base), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_add_breakpoint(nullptr, 0, ram_base), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_remove_breakpoint(nullptr, 0, ram_base), MYM_ERROR_INVALID_ARGUMENT);
}

// INT-DBG-010.
TEST(CApi, Translate) {
    const CMachine m;
    uint64_t physical = 1;
    // In M-mode at reset nothing is translated.
    ASSERT_EQ(mym_machine_translate(m.machine, 0, ram_base + 0x123, MYM_ACCESS_READ, &physical),
              MYM_OK);
    EXPECT_EQ(physical, ram_base + 0x123);
    ASSERT_EQ(mym_machine_translate(m.machine, 0, 0x1000, MYM_ACCESS_EXECUTE, &physical), MYM_OK)
        << "translation does not ask whether anything is there";

    // Sv39 with an empty root table, used for data through mstatus.MPRV.
    ASSERT_EQ(mym_machine_write_csr(m.machine, 0, 0x180, (uint64_t{8} << 60) | 0x80010), MYM_OK);
    ASSERT_EQ(mym_machine_write_csr(m.machine, 0, 0x300, (1u << 17) | (1u << 11)), MYM_OK);
    physical = 1;
    EXPECT_EQ(mym_machine_translate(m.machine, 0, ram_base, MYM_ACCESS_WRITE, &physical),
              MYM_ERROR_NOT_MAPPED);
    EXPECT_EQ(physical, 0u);
    EXPECT_EQ(mym_machine_translate(m.machine, 0, ram_base, MYM_ACCESS_EXECUTE, &physical), MYM_OK)
        << "fetches are still made in M-mode";

    EXPECT_EQ(mym_machine_translate(m.machine, 1, ram_base, MYM_ACCESS_READ, &physical),
              MYM_ERROR_INVALID_ARGUMENT);
    // NOLINTBEGIN(clang-analyzer-optin.core.EnumCastOutOfRange): deliberate.
    EXPECT_EQ(mym_machine_translate(m.machine, 0, ram_base, static_cast<mym_access>(3), &physical),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(
        mym_machine_translate(m.machine, 0, ram_base, static_cast<mym_access>(0x101), &physical),
        MYM_ERROR_INVALID_ARGUMENT);
    // NOLINTEND(clang-analyzer-optin.core.EnumCastOutOfRange)
    EXPECT_EQ(mym_machine_translate(m.machine, 0, ram_base, MYM_ACCESS_READ, nullptr),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_translate(nullptr, 0, ram_base, MYM_ACCESS_READ, &physical),
              MYM_ERROR_INVALID_ARGUMENT);
}

// INT-SNAP-001, INT-SNAP-003, INT-SNAP-005, INT-DEV-001, VER-UNIT-003: a snapshot is taken
// into the machine and collected from it in pieces, and a machine created
// from it is the machine it was taken of.
TEST(CApi, SnapshotAndRestore) {
    CMachine m;
    m.load({addi(s0, s0, 1), jal(zero, -4)});
    mym_run_result result;
    ASSERT_EQ(mym_machine_run(m.machine, 10, &result), MYM_OK);

    uint64_t size = 0;
    ASSERT_EQ(mym_machine_snapshot(m.machine, &size), MYM_OK);
    ASSERT_GT(size, 64u);
    // Collected a piece at a time; then there is no more of it.
    std::vector<mym::u8> snapshot;
    for (;;) {
        mym::u8 piece[1000];
        size_t taken = 0;
        ASSERT_EQ(mym_machine_snapshot_read(m.machine, piece, sizeof(piece), &taken), MYM_OK);
        if (taken == 0) {
            break;
        }
        snapshot.insert(snapshot.end(), piece, piece + taken);
    }
    EXPECT_EQ(snapshot.size(), size);
    // Taking one did not change the machine, and a second is the same.
    uint64_t again = 0;
    ASSERT_EQ(mym_machine_snapshot(m.machine, &again), MYM_OK);
    EXPECT_EQ(again, size);
    size_t none = 1;
    EXPECT_EQ(mym_machine_snapshot_read(m.machine, nullptr, 0, &none), MYM_OK);
    EXPECT_EQ(none, 0u);

    // The copy has the original's RAM size, which is not the default, and
    // goes on where the original was.
    mym_machine* copy = nullptr;
    ASSERT_EQ(mym_machine_restore(nullptr, snapshot.data(), snapshot.size(), &copy), MYM_OK);
    ASSERT_NE(copy, nullptr);
    uint64_t original_count = 0;
    uint64_t copied_count = 0;
    ASSERT_EQ(mym_machine_run(m.machine, 10, &result), MYM_OK);
    ASSERT_EQ(mym_machine_run(copy, 10, &result), MYM_OK);
    EXPECT_EQ(mym_machine_read_register(m.machine, 0, s0, &original_count), MYM_OK);
    EXPECT_EQ(mym_machine_read_register(copy, 0, s0, &copied_count), MYM_OK);
    EXPECT_EQ(copied_count, original_count);
    EXPECT_EQ(copied_count, 1000u);
    mym::u8 byte = 0;
    EXPECT_EQ(mym_machine_read_memory(copy, ram_base + (1u << 20), &byte, 1),
              MYM_ERROR_INVALID_ARGUMENT)
        << "it has 1 MiB";
    mym_machine_destroy(copy);

    // The configuration says what tier runs it, and nothing else.
    mym_machine_config config;
    mym_machine_config_init(&config);
    config.ram_mib = 0; // not looked at
    config.tier_policy = MYM_TIER_INTERPRETER_ONLY;
    ASSERT_EQ(mym_machine_restore(&config, snapshot.data(), snapshot.size(), &copy), MYM_OK);
    mym_machine_destroy(copy);
}

// INT-SNAP-002, INT-SNAP-004, INT-C-004: what is not a snapshot this mym
// reads is refused, with nothing created.
TEST(CApi, RestoreRefusesWhatIsNotASnapshot) {
    CMachine m;
    uint64_t size = 0;
    ASSERT_EQ(mym_machine_snapshot(m.machine, &size), MYM_OK);
    std::vector<mym::u8> snapshot(size);
    size_t taken = 0;
    ASSERT_EQ(mym_machine_snapshot_read(m.machine, snapshot.data(), snapshot.size(), &taken),
              MYM_OK);
    ASSERT_EQ(taken, size);

    static char marker;
    const auto restore = [&](const void* data, size_t length) {
        auto* machine = reinterpret_cast<mym_machine*>(&marker);
        const mym_status status = mym_machine_restore(nullptr, data, length, &machine);
        EXPECT_EQ(machine, nullptr) << "nothing is created";
        return status;
    };
    EXPECT_EQ(restore(snapshot.data(), snapshot.size() - 1), MYM_ERROR_INVALID_SNAPSHOT);
    EXPECT_EQ(restore("not a snapshot at all", 21), MYM_ERROR_INVALID_SNAPSHOT);
    EXPECT_EQ(restore(snapshot.data(), 0), MYM_ERROR_INVALID_SNAPSHOT);
    EXPECT_EQ(restore(nullptr, 0), MYM_ERROR_INVALID_ARGUMENT);
    snapshot[8] ^= 0xff; // the format version
    EXPECT_EQ(restore(snapshot.data(), snapshot.size()), MYM_ERROR_UNSUPPORTED);
    snapshot[8] ^= 0xff;

    EXPECT_EQ(mym_machine_restore(nullptr, snapshot.data(), snapshot.size(), nullptr),
              MYM_ERROR_INVALID_ARGUMENT);
    mym_machine_config config;
    mym_machine_config_init(&config);
    config.struct_size = 1;
    mym_machine* machine = nullptr;
    EXPECT_EQ(mym_machine_restore(&config, snapshot.data(), snapshot.size(), &machine),
              MYM_ERROR_INVALID_ARGUMENT);

    EXPECT_EQ(mym_machine_snapshot(nullptr, &size), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_snapshot(m.machine, nullptr), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_snapshot_read(nullptr, snapshot.data(), 1, &taken),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_snapshot_read(m.machine, snapshot.data(), 1, nullptr),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_snapshot_read(m.machine, nullptr, 1, &taken), MYM_ERROR_INVALID_ARGUMENT);
}

// INT-DBG-004, INT-DBG-009: the layout of a trace record, as mym.h documents it.
TEST(CApi, Trace) {
    const CMachine m;
    m.load({li(a0, 9), spin()});
    ASSERT_EQ(mym_machine_set_trace(m.machine, 1), MYM_OK);
    ASSERT_EQ(mym_machine_step(m.machine, 0, nullptr), MYM_OK);

    unsigned char record[MYM_TRACE_RECORD_MAX];
    size_t size = 99;
    EXPECT_EQ(mym_machine_trace_read(m.machine, record, 8, &size), MYM_ERROR_INVALID_ARGUMENT)
        << "too small for the record";
    EXPECT_EQ(size, 0u);
    ASSERT_EQ(mym_machine_trace_read(m.machine, record, sizeof(record), &size), MYM_OK);
    ASSERT_EQ(size, MYM_TRACE_HEADER_SIZE + MYM_TRACE_CHANGE_SIZE);
    const unsigned char expected[] = {
        48,
        0,
        0,
        0,                 // size
        MYM_TRACE_RETIRED, // kind
        3,                 // M-mode
        0,
        0, // hart
        0,
        0,
        0,
        0x80,
        0,
        0,
        0,
        0, // pc
        0x13,
        0x05,
        0x90,
        0x00, // li a0, 9
        1,
        0,
        0,
        0, // one change
        MYM_TRACE_CHANGE_X,
        8,
        10,
        0,
        0,
        0,
        0,
        0, // x10, eight bytes
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0, // no address
        9,
        0,
        0,
        0,
        0,
        0,
        0,
        0, // the new value
    };
    EXPECT_EQ(std::memcmp(record, expected, sizeof(expected)), 0);
    ASSERT_EQ(mym_machine_trace_read(m.machine, record, sizeof(record), &size), MYM_OK);
    EXPECT_EQ(size, 0u);

    // A full trace ends the slice.
    mym_run_result result;
    ASSERT_EQ(mym_machine_run(m.machine, 1'000'000, &result), MYM_OK);
    EXPECT_EQ(result.reason, MYM_STOP_TRACE_FULL);
    ASSERT_EQ(mym_machine_set_trace(m.machine, 0), MYM_OK);

    EXPECT_EQ(mym_machine_set_trace(nullptr, 1), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_trace_read(nullptr, record, sizeof(record), &size),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_trace_read(m.machine, record, sizeof(record), nullptr),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_trace_read(m.machine, nullptr, 1, &size), MYM_ERROR_INVALID_ARGUMENT);
}

// --- Disks -------------------------------------------------------------------

namespace {

/// A machine of 1 MiB with one disk.
mym_status create_with_disk(const mym_disk_config& disk, mym_machine** machine) {
    mym_machine_config config;
    mym_machine_config_init(&config);
    config.ram_mib = 1;
    config.tier_policy = MYM_TIER_INTERPRETER_ONLY;
    config.disks = &disk;
    config.disk_count = 1;
    return mym_machine_create(&config, machine);
}

/// Loads the guest that makes one request of the disk, runs it to its
/// power-off and returns its exit code: the status the disk answered with.
uint32_t run_disk_guest(mym_machine* machine, uint32_t type, uint64_t sector,
                        const std::vector<mym::u8>& data) {
    const std::vector<mym::u8> code = mymtest::disk_guest();
    const std::vector<mym::u8> request = mymtest::disk_guest_request(type, sector, data);
    EXPECT_EQ(mym_machine_load_raw(machine, ram_base, code.data(), code.size()), MYM_OK);
    EXPECT_EQ(mym_machine_load_raw(machine, ram_base + mymtest::disk_guest_data, request.data(),
                                   request.size()),
              MYM_OK);
    mym_run_result result{};
    EXPECT_EQ(mym_machine_run(machine, 1000, &result), MYM_OK);
    EXPECT_EQ(result.reason, MYM_STOP_POWER_OFF);
    return result.exit_code;
}

} // namespace

// INT-CFG-001, INT-CFG-005: a configuration without disks has none, and one
// from before there were disks is still a configuration.
TEST(CApi, ConfigInitHasNoDisks) {
    mym_machine_config config;
    std::memset(&config, 0xff, sizeof(config));
    mym_machine_config_init(&config);
    EXPECT_EQ(config.disks, nullptr);
    EXPECT_EQ(config.disk_count, 0u);

    // A caller compiled before the disks were added: its structure ends
    // before them, and what lies there is not read.
    std::memset(&config.disks, 0xff, sizeof(config.disks));
    config.disk_count = 99;
    config.ram_mib = 1;
    config.struct_size = offsetof(mym_machine_config, disks);
    mym_machine* machine = nullptr;
    EXPECT_EQ(mym_machine_create(&config, &machine), MYM_OK);
    mym_machine_destroy(machine);
}

// INT-CFG-002, INT-CFG-005: the disks of a configuration are checked, and a
// file that is no disk file is refused, with nothing created.
TEST(CApi, CreateRejectsBadDisks) {
    const mymtest::TempFile file(std::vector<mym::u8>(4096, 1));
    const std::string path = file.path();
    static char marker;
    const auto create = [&](mym_disk_config disk, uint32_t count = 1) {
        mym_machine_config config;
        mym_machine_config_init(&config);
        config.ram_mib = 1;
        const mym_disk_config disks[5] = {disk, disk, disk, disk, disk};
        config.disks = disks;
        config.disk_count = count;
        auto* machine = reinterpret_cast<mym_machine*>(&marker);
        const mym_status status = mym_machine_create(&config, &machine);
        if (status == MYM_OK) {
            mym_machine_destroy(machine);
        } else {
            EXPECT_EQ(machine, nullptr) << "*out is NULL on failure";
        }
        return status;
    };
    const mym_disk_config good{path.c_str(), 0, 0};
    EXPECT_EQ(create(good), MYM_OK);
    EXPECT_EQ(create(good, 4), MYM_OK);
    EXPECT_EQ(create(good, 5), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(create({nullptr, 0, 0}), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(create({path.c_str(), 4, 0}), MYM_ERROR_INVALID_ARGUMENT) << "no such flag";
    EXPECT_EQ(create({path.c_str(), MYM_DISK_READ_ONLY | MYM_DISK_COMMIT, 0}),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(create({path.c_str(), 0, 100}), MYM_ERROR_INVALID_ARGUMENT) << "not whole blocks";
    EXPECT_EQ(create({path.c_str(), MYM_DISK_READ_ONLY, 100}), MYM_OK);
    EXPECT_EQ(create({path.c_str(), MYM_DISK_COMMIT, 4096}), MYM_OK);

    const std::string missing = path + ".is-not-there";
    EXPECT_EQ(create({missing.c_str(), 0, 0}), MYM_ERROR_HOST_FAILURE);
    const mymtest::TempFile ragged(std::vector<mym::u8>(1000, 1));
    const std::string ragged_path = ragged.path();
    EXPECT_EQ(create({ragged_path.c_str(), 0, 0}), MYM_ERROR_INVALID_IMAGE);

    mym_machine_config config;
    mym_machine_config_init(&config);
    config.disk_count = 1; // and no disks
    auto* machine = reinterpret_cast<mym_machine*>(&marker);
    EXPECT_EQ(mym_machine_create(&config, &machine), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(machine, nullptr);
}

// INT-DISK-001, BEH-DEV-066, VER-UNIT-003: a guest writes to its disk, and
// the file has what it wrote once the disk is committed, and not before.
TEST(CApi, CommitsWhatAGuestWroteToItsDisk) {
    const std::vector<mym::u8> content(16 * 512, 0x11);
    const mymtest::TempFile file(content);
    const std::string path = file.path();
    const std::vector<mym::u8> written(512, 0x6b);

    mym_machine* machine = nullptr;
    ASSERT_EQ(create_with_disk({path.c_str(), MYM_DISK_COMMIT, 0}, &machine), MYM_OK);
    EXPECT_EQ(run_disk_guest(machine, 1, 5, written), 0u);
    EXPECT_EQ(file.contents(), content);
    EXPECT_EQ(mym_machine_disk_commit(machine, 0), MYM_OK) << "after the power-off";
    std::vector<mym::u8> expected = content;
    std::copy(written.begin(), written.end(), expected.begin() + 5 * 512);
    EXPECT_EQ(file.contents(), expected);
    EXPECT_EQ(mym_machine_disk_commit(machine, 0), MYM_OK) << "nothing more to write";
    EXPECT_EQ(mym_machine_disk_commit(machine, 1), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(mym_machine_disk_commit(nullptr, 0), MYM_ERROR_INVALID_ARGUMENT);
    mym_machine_destroy(machine);

    // A disk that is not to be committed keeps what was written to itself,
    // and a read-only one refuses the write.
    ASSERT_EQ(create_with_disk({path.c_str(), 0, 0}, &machine), MYM_OK);
    EXPECT_EQ(run_disk_guest(machine, 1, 6, written), 0u);
    EXPECT_EQ(mym_machine_disk_commit(machine, 0), MYM_ERROR_INVALID_STATE);
    mym_machine_destroy(machine);
    ASSERT_EQ(create_with_disk({path.c_str(), MYM_DISK_READ_ONLY, 0}, &machine), MYM_OK);
    EXPECT_EQ(run_disk_guest(machine, 1, 6, written), 1u) << "an I/O error";
    mym_machine_destroy(machine);
    EXPECT_EQ(file.contents(), expected);

    // A write past the write capacity is an I/O error too (BEH-DEV-064).
    ASSERT_EQ(create_with_disk({path.c_str(), 0, 4096}, &machine), MYM_OK);
    EXPECT_EQ(run_disk_guest(machine, 1, 7, std::vector<mym::u8>(1024, 1)), 1u);
    mym_machine_destroy(machine);
}

// INT-SNAP-006, INT-SNAP-007: a snapshot of a machine with a disk is
// restored beside the file it was taken with, named again, and no other.
TEST(CApi, RestoresAMachineBesideItsDiskFile) {
    const std::vector<mym::u8> content(16 * 512, 0x22);
    const mymtest::TempFile file(content);
    const std::string path = file.path();
    mym_machine* machine = nullptr;
    ASSERT_EQ(create_with_disk({path.c_str(), 0, 8192}, &machine), MYM_OK);
    EXPECT_EQ(run_disk_guest(machine, 1, 2, std::vector<mym::u8>(512, 0x7c)), 0u);
    uint64_t size = 0;
    ASSERT_EQ(mym_machine_snapshot(machine, &size), MYM_OK);
    std::vector<mym::u8> snapshot(size);
    size_t taken = 0;
    ASSERT_EQ(mym_machine_snapshot_read(machine, snapshot.data(), snapshot.size(), &taken), MYM_OK);
    mym_machine_destroy(machine);

    mym_machine_config config;
    mym_machine_config_init(&config);
    mym_machine* copy = nullptr;
    EXPECT_EQ(mym_machine_restore(&config, snapshot.data(), snapshot.size(), &copy),
              MYM_ERROR_DISK_MISMATCH)
        << "no file was named";
    EXPECT_EQ(copy, nullptr);
    EXPECT_EQ(mym_machine_restore(nullptr, snapshot.data(), snapshot.size(), &copy),
              MYM_ERROR_DISK_MISMATCH);

    const mymtest::TempFile other(std::vector<mym::u8>(16 * 512, 0x23));
    const std::string other_path = other.path();
    mym_disk_config disk{other_path.c_str(), 0, 0};
    config.disks = &disk;
    config.disk_count = 1;
    EXPECT_EQ(mym_machine_restore(&config, snapshot.data(), snapshot.size(), &copy),
              MYM_ERROR_DISK_MISMATCH);

    // The file itself, to be committed this time: the delta is the
    // snapshot's, and goes into the file.
    disk = {path.c_str(), MYM_DISK_COMMIT, 0};
    ASSERT_EQ(mym_machine_restore(&config, snapshot.data(), snapshot.size(), &copy), MYM_OK);
    EXPECT_EQ(mym_machine_disk_commit(copy, 0), MYM_OK);
    mym_machine_destroy(copy);
    std::vector<mym::u8> expected = content;
    std::fill_n(expected.begin() + 2 * 512, 512, mym::u8{0x7c});
    EXPECT_EQ(file.contents(), expected);
}
