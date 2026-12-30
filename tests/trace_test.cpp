// The instruction trace (INT-DBG-004, INT-DBG-005, IMP-TRACE-001).

#include "core/error.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

#include <map>
#include <vector>

using namespace rv;
using mym::Machine;
using mym::StopReason;
using mym::u16;
using mym::u32;
using mym::u64;
using mym::u8;
using mymtest::load_program;
using mymtest::ram_base;
using mymtest::TestMachine;

namespace {

namespace csr = mym::csr;
namespace trace = mym::trace;

struct Change {
    u8 kind;
    unsigned size;
    u32 number;
    u64 address;
    u64 value;
};

struct Record {
    u8 kind;
    u32 privilege;
    u32 hart;
    u64 pc;
    u32 instruction;
    std::vector<Change> changes;

    /// The new value of a register or CSR this record changed.
    u64 value(u8 change_kind, u32 number) const {
        for (const Change& change : changes) {
            if (change.kind == change_kind && change.number == number) {
                return change.value;
            }
        }
        ADD_FAILURE() << "no change of kind " << int{change_kind} << " number " << number;
        return 0;
    }
};

/// Takes and decodes everything in the machine's trace.
std::vector<Record> take(Machine& machine) {
    std::vector<Record> records;
    std::vector<u8> buffer(trace::max_record_size);
    for (;;) {
        const std::size_t size = machine.trace_read(buffer.data(), buffer.size());
        if (size == 0) {
            return records;
        }
        for (std::size_t at = 0; at < size;) {
            const u8* const header = buffer.data() + at;
            const u32 record_size = mym::load_le<u32>(header);
            Record record{header[4],
                          header[5],
                          mym::load_le<u16>(header + 6),
                          mym::load_le<u64>(header + 8),
                          mym::load_le<u32>(header + 16),
                          {}};
            const u32 count = mym::load_le<u32>(header + 20);
            EXPECT_EQ(record_size, trace::header_size + count * trace::change_size);
            for (u32 index = 0; index < count; ++index) {
                const u8* const change = header + trace::header_size + index * trace::change_size;
                record.changes.push_back(Change{change[0], change[1], mym::load_le<u16>(change + 2),
                                                mym::load_le<u64>(change + 8),
                                                mym::load_le<u64>(change + 16)});
            }
            records.push_back(std::move(record));
            at += record_size;
        }
    }
}

} // namespace

TEST(Trace, RecordsEachRetiredInstructionAndItsChanges) {
    TestMachine m({li(a0, 5), sw(a0, a1, 4), 0x0505'0505 /* c.addi a0, 1, twice */, nop()});
    m.hart.x[a1] = ram_base + 0x1000;
    m.machine.set_trace(true);
    EXPECT_TRUE(m.machine.trace_enabled());
    m.step(4);
    const std::vector<Record> records = take(m.machine);
    ASSERT_EQ(records.size(), 4u);

    EXPECT_EQ(records[0].kind, trace::retired);
    EXPECT_EQ(records[0].privilege, mym::privilege::machine);
    EXPECT_EQ(records[0].hart, 0u);
    EXPECT_EQ(records[0].pc, ram_base);
    EXPECT_EQ(records[0].instruction, li(a0, 5));
    ASSERT_EQ(records[0].changes.size(), 1u);
    EXPECT_EQ(records[0].value(trace::integer_register, a0), 5u);

    ASSERT_EQ(records[1].changes.size(), 1u);
    const Change& store = records[1].changes[0];
    EXPECT_EQ(store.kind, trace::memory);
    EXPECT_EQ(store.size, 4u);
    EXPECT_EQ(store.address, ram_base + 0x1004);
    EXPECT_EQ(store.value, 5u);

    EXPECT_EQ(records[2].pc, ram_base + 8);
    EXPECT_EQ(records[2].instruction, 0x0505u) << "a compressed instruction is its 16 bits";
    EXPECT_EQ(records[3].pc, ram_base + 10);
    EXPECT_EQ(records[3].value(trace::integer_register, a0), 7u);
    EXPECT_TRUE(take(m.machine).empty());
}

TEST(Trace, RecordsTrapsWithTheStateTheyChange) {
    TestMachine m({rv::ecall, ld(a0, a1, 0)});
    m.hart.mtvec = ram_base + 4;
    m.hart.x[a1] = 0x4000; // nothing there
    m.machine.set_trace(true);
    m.step(2);
    const std::vector<Record> records = take(m.machine);
    ASSERT_EQ(records.size(), 2u);
    EXPECT_EQ(records[0].kind, trace::trap);
    EXPECT_EQ(records[0].pc, ram_base);
    EXPECT_EQ(records[0].instruction, rv::ecall);
    EXPECT_EQ(records[0].value(trace::csr, csr::mcause), mym::cause::machine_ecall);
    EXPECT_EQ(records[0].value(trace::csr, csr::mepc), ram_base);
    EXPECT_NE(records[0].value(trace::csr, csr::mstatus) & mym::mstatus::mpp, 0u);

    EXPECT_EQ(records[1].kind, trace::trap);
    EXPECT_EQ(records[1].pc, ram_base + 4);
    EXPECT_EQ(records[1].value(trace::csr, csr::mcause), mym::cause::load_access);
    EXPECT_EQ(records[1].value(trace::csr, csr::mtval), 0x4000u);
    EXPECT_EQ(records[1].value(trace::csr, csr::mepc), ram_base + 4);
}

TEST(Trace, RecordsFloatingPointAndAtomicChanges) {
    TestMachine m({
        op_fp(0x79, 0, 1, a0, 0), // fmv.d.x f1, a0
        amo(0x00, 3, a2, a1, a0), // amoadd.d a2, a0, (a1)
        cbo(4, a1),               // cbo.zero
    });
    m.machine.write_csr(0, csr::mstatus, mym::mstatus::fs & (mym::mstatus::fs >> 1)); // initial
    m.hart.x[a0] = 3;
    m.hart.x[a1] = ram_base + 0x2000;
    m.write64(ram_base + 0x2000, 40);
    m.machine.set_trace(true);
    m.step(3);
    const std::vector<Record> records = take(m.machine);
    ASSERT_EQ(records.size(), 3u);
    EXPECT_EQ(records[0].value(trace::float_register, 1), 3u);
    EXPECT_EQ(records[0].value(trace::csr, csr::mstatus) & mym::mstatus::fs, mym::mstatus::fs)
        << "the floating-point state became dirty";
    EXPECT_EQ(records[1].value(trace::integer_register, a2), 40u);
    EXPECT_EQ(records[1].value(trace::memory, 0), 43u);
    EXPECT_EQ(records[2].changes.size(), 8u) << "cbo.zero stores a 64-byte block";
    EXPECT_EQ(records[2].changes[7].address, ram_base + 0x2038);
    EXPECT_EQ(m.read64(ram_base + 0x2000), 0u);
}

TEST(Trace, RecordsInterruptsAsTraps) {
    TestMachine m({nop(), nop()});
    m.hart.mtvec = ram_base + 4;
    m.machine.write_csr(0, csr::mie, mym::interrupt::msi);
    m.machine.write_csr(0, csr::mstatus, mym::mstatus::mie);
    m.hart.msip = true;
    m.machine.set_trace(true);
    m.step();
    const std::vector<Record> records = take(m.machine);
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records[0].kind, trace::trap);
    EXPECT_EQ(records[0].pc, ram_base);
    EXPECT_EQ(records[0].value(trace::csr, csr::mcause),
              mym::cause::interrupt_flag | mym::interrupt::machine_software);
}

// INT-DBG-005, IMP-TRACE-002: the trace changes nothing the guest can see. A program with a
// timer interrupt, a wait and memory traffic ends in the same state, at the
// same guest time, traced or not, and the trace accounts for every
// instruction retired.
TEST(Trace, DoesNotChangeBehaviour) {
    const auto run = [](bool traced, u64& records_seen) {
        mym::MachineConfig config = mymtest::small_config();
        config.instructions_per_tick = 10;
        Machine machine(config);
        load_program(machine, {
                                  lui(t0, 0x2004), // mtimecmp
                                  li(t1, 9),
                                  sd(t1, t0, 0),
                                  auipc(t2, 0),
                                  addi(t2, t2, 0x100 - 12),
                                  csrw(csr::mtvec, t2),
                                  li(t2, 0x80),
                                  csrw(csr::mie, t2),
                                  csrrsi(zero, csr::mstatus, 8),
                                  addi(a1, a1, 1), // loop:
                                  sd(a1, sp, 0),
                                  rv::wfi,
                                  jal(zero, -12),
                              });
        load_program(machine,
                     {addi(a2, a2, 1), ld(t1, t0, 0), addi(t1, t1, 7), sd(t1, t0, 0), rv::mret},
                     ram_base + 0x100);
        machine.write_register(0, sp, ram_base + 0x3000);
        machine.set_trace(traced);
        records_seen = 0;
        u64 retired_records = 0;
        for (int slice = 0; slice < 40; ++slice) {
            EXPECT_EQ(machine.run(13).reason, StopReason::budget_exhausted);
            for (const Record& record : take(machine)) {
                ++records_seen;
                retired_records += record.kind == trace::retired ? 1 : 0;
            }
        }
        const mym::Hart& hart = machine.hart(0);
        if (traced) {
            EXPECT_EQ(retired_records, hart.retired());
        }
        EXPECT_GT(hart.x[a2], 20u) << "the timer interrupt kept firing";
        std::vector<u64> state(std::begin(hart.x), std::end(hart.x));
        state.insert(state.end(), {hart.pc, hart.clock, hart.retired(), hart.mepc, hart.mstatus,
                                   hart.mtimecmp, u64{hart.waiting}});
        u8 stored[8];
        machine.read_memory(ram_base + 0x3000, stored);
        state.push_back(mym::load_le<u64>(stored));
        return state;
    };
    u64 untraced_records = 0;
    u64 traced_records = 0;
    const std::vector<u64> plain = run(false, untraced_records);
    EXPECT_EQ(run(true, traced_records), plain);
    EXPECT_EQ(untraced_records, 0u);
    EXPECT_GT(traced_records, 100u);
}

// INT-DBG-009.
TEST(Trace, IsReadInWholeRecords) {
    TestMachine m({nop(), li(a0, 1), nop()});
    m.machine.set_trace(true);
    m.step(3);
    m.machine.set_trace(false); // records not yet read are kept
    u8 buffer[128];
    EXPECT_THROW(m.machine.trace_read(buffer, 23), mym::Error) << "too small for the first record";
    // Records of 24, 48 and 24 bytes: 80 bytes hold the first two only.
    EXPECT_EQ(m.machine.trace_read(buffer, 80), 72u);
    EXPECT_EQ(mym::load_le<u32>(buffer), 24u);
    EXPECT_EQ(mym::load_le<u32>(buffer + 24), 48u);
    EXPECT_EQ(m.machine.trace_read(buffer, sizeof(buffer)), 24u);
    EXPECT_EQ(m.machine.trace_read(buffer, sizeof(buffer)), 0u);
    EXPECT_EQ(m.machine.trace_read(nullptr, 0), 0u);
    m.step();
    EXPECT_EQ(m.machine.trace_read(buffer, sizeof(buffer)), 0u) << "the trace is off";
}

// INT-DBG-009: a slice ends rather than let the trace grow without limit.
TEST(Trace, EndsTheSliceWhenFull) {
    TestMachine m({spin()});
    m.machine.set_trace(true);
    const mym::RunResult result = m.machine.run(1'000'000);
    EXPECT_EQ(result.reason, StopReason::trace_full);
    const u64 retired = m.hart.retired();
    EXPECT_EQ(retired, (trace::buffer_limit + trace::header_size - 1) / trace::header_size);
    EXPECT_EQ(m.machine.run(1).reason, StopReason::trace_full) << "until the trace is read";
    EXPECT_EQ(m.hart.retired(), retired);
    EXPECT_EQ(take(m.machine).size(), retired);
    EXPECT_EQ(m.machine.run(1).reason, StopReason::budget_exhausted);
}
