// Instruction semantics, traps and CSRs of the interpreter.

#include "guest_code.hpp"

#include <gtest/gtest.h>

#include <type_traits>

using namespace rv;
using mym::u64;
using mymtest::load_program;
using mymtest::ram_base;
using mymtest::TestMachine;

namespace {

constexpr u64 trap_handler = ram_base + 0x400;

/// Points mtvec at a handler address, in two steps of the test's program.
constexpr u32 handler_offset = 0x400;

} // namespace

// IMP-SEAM-001: the state the tiers share has a layout that is defined, so
// that compiled code can address it by offset, and a hart is reached through
// it without any adjustment. hart.hpp asserts the offsets themselves.
static_assert(std::is_standard_layout_v<mym::HartState>);
static_assert(std::is_base_of_v<mym::HartState, mym::Hart>);

TEST(Interpreter, SharedStateIsTheHartItself) {
    TestMachine m({li(a0, 5)});
    mym::HartState& state = m.hart;
    m.step(1);
    EXPECT_EQ(state.x[a0], 5u);
    EXPECT_EQ(state.pc, ram_base + 4);
    EXPECT_EQ(state.clock, 1u);
}

TEST(Interpreter, ComputesWithIntegerRegisters) {
    TestMachine m(
        {li(a0, 5), li(a1, -3), add(a2, a0, a1), slli(a3, a0, 60), op(0x20, 0, a4, a0, a1)});
    m.step(5);
    EXPECT_EQ(m.hart.x[a2], 2u);
    EXPECT_EQ(m.hart.x[a3], u64{5} << 60);
    EXPECT_EQ(m.hart.x[a4], 8u);
    EXPECT_EQ(m.hart.pc, ram_base + 20);
}

TEST(Interpreter, KeepsX0Zero) {
    TestMachine m({li(zero, 7), add(a0, zero, zero), ld(zero, zero, 0)});
    m.hart.x[a0] = 1;
    m.step(2);
    EXPECT_EQ(m.hart.x[0], 0u);
    EXPECT_EQ(m.hart.x[a0], 0u);
}

TEST(Interpreter, BranchesAndJumps) {
    TestMachine m({
        li(a0, 1),
        beq(a0, zero, 8), // not taken
        bne(a0, zero, 8), // taken, skips the next word
        li(a1, 99),
        jal(ra, 8), // skips the next word
        li(a1, 98),
        jalr(t0, ra, 5), // to ra + 4: bit 0 of the target is cleared
    });
    m.hart.x[a1] = 0;
    m.step(5);
    EXPECT_EQ(m.hart.x[a1], 0u);
    EXPECT_EQ(m.hart.x[ra], ram_base + 20);
    EXPECT_EQ(m.hart.pc, ram_base + 24);
    m.step();
    EXPECT_EQ(m.hart.pc, ram_base + 24) << "jalr to its own address";
    EXPECT_EQ(m.hart.x[t0], ram_base + 28);
}

// BEH-ARCH-001: misaligned loads and stores succeed, including across a page.
TEST(Interpreter, AllowsMisalignedAccess) {
    TestMachine m({sd(a1, a0, 0), ld(a2, a0, 0), load(2, a3, a0, 1), load(1, a4, a0, 3)});
    m.hart.x[a0] = ram_base + 0x1ffd; // straddles two pages
    m.hart.x[a1] = 0x8877'6655'4433'2211;
    m.step(4);
    EXPECT_EQ(m.hart.x[a2], 0x8877'6655'4433'2211u);
    EXPECT_EQ(m.hart.x[a3], 0x5544'3322u);
    EXPECT_EQ(m.hart.x[a4], 0x5544u);
    EXPECT_EQ(m.read64(ram_base + 0x1ffd), 0x8877'6655'4433'2211u);
    EXPECT_EQ(m.hart.mcause, 0u);
}

TEST(Interpreter, SignExtendsLoads) {
    TestMachine m({load(0, a1, a0, 0), load(1, a2, a0, 0), load(2, a3, a0, 0), load(4, a4, a0, 0),
                   load(6, a5, a0, 0)});
    m.hart.x[a0] = ram_base + 0x100;
    m.write64(ram_base + 0x100, 0xffff'ffff'ffff'ff80);
    m.step(5);
    EXPECT_EQ(m.hart.x[a1], 0xffff'ffff'ffff'ff80u);
    EXPECT_EQ(m.hart.x[a2], 0xffff'ffff'ffff'ff80u);
    EXPECT_EQ(m.hart.x[a3], 0xffff'ffff'ffff'ff80u);
    EXPECT_EQ(m.hart.x[a4], 0x80u);
    EXPECT_EQ(m.hart.x[a5], 0xffff'ff80u);
}

// BEH-MEM-002: an address with no device and no RAM raises an access fault.
TEST(Interpreter, FaultsOutsideTheMemoryMap) {
    TestMachine m({ld(a1, a0, 0), sd(a1, a0, 0)});
    m.hart.mtvec = trap_handler;
    m.hart.x[a0] = 0x5000'0000;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::load_access);
    EXPECT_EQ(m.hart.mtval, 0x5000'0000u);
    EXPECT_EQ(m.hart.mepc, ram_base);
    EXPECT_EQ(m.hart.pc, trap_handler);

    m.hart.pc = ram_base + 4;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::store_access);

    m.hart.pc = 0x1000; // nothing to execute there
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::fetch_access);
    EXPECT_EQ(m.hart.mtval, 0x1000u);
}

TEST(Interpreter, FaultsOnAnAccessThatRunsOffTheEndOfRam) {
    TestMachine m({ld(a1, a0, 0)});
    m.hart.mtvec = trap_handler;
    m.hart.x[a0] = ram_base + mym::platform::mib - 4;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::load_access);
}

// BEH-ISA-004: reserved and unimplemented encodings are illegal instructions.
TEST(Interpreter, TrapsOnIllegalInstructions) {
    const u32 illegal[] = {
        0x0000'0000,                 // defined illegal
        0xffff'ffff,                 // reserved long encoding
        op(0x7f, 0, a0, a0, a0),     // no such OP
        csrr(a0, 0x181),             // no such CSR
        csrr(a0, 0x600),             // hstatus: there is no hypervisor extension
        csrw(mym::csr::mhartid, a0), // read-only CSR
        op_fp(0x00, 0, 0, 0, 0),     // fadd.s with FS off
        0x0000'0057,                 // vector: not implemented
        op(0x07, 1, a0, a0, a0),     // beside czero.eqz, and reserved
        0x1040'0073,                 // beside wfi, and reserved
    };
    for (const u32 word : illegal) {
        TestMachine m({word});
        m.hart.mtvec = trap_handler;
        m.step();
        EXPECT_EQ(m.hart.mcause, mym::cause::illegal_instruction) << std::hex << word;
        EXPECT_EQ(m.hart.mtval, word) << std::hex << word;
        EXPECT_EQ(m.hart.retired(), 0u) << "a trapping instruction must not retire (IMP-SEAM-004)";
    }
}

// BEH-ARCH-006: ebreak is an ordinary breakpoint exception for the guest.
TEST(Interpreter, DeliversEcallAndEbreakToTheGuest) {
    TestMachine m({rv::ecall, rv::ebreak});
    m.hart.mtvec = trap_handler;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::machine_ecall);
    EXPECT_EQ(m.hart.mepc, ram_base);
    m.hart.pc = ram_base + 4;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::breakpoint);
    EXPECT_EQ(m.hart.mtval, ram_base + 4);
}

TEST(Interpreter, TrapEntryAndMretSaveAndRestoreInterruptEnable) {
    TestMachine m({rv::ecall});
    load_program(m.machine, {rv::mret}, ram_base + handler_offset);
    m.hart.mtvec = trap_handler;
    m.machine.write_csr(0, mym::csr::mstatus, mym::mstatus::mie);
    m.step();
    u64 status = m.machine.read_csr(0, mym::csr::mstatus);
    EXPECT_EQ(status & mym::mstatus::mie, 0u);
    EXPECT_NE(status & mym::mstatus::mpie, 0u);
    EXPECT_EQ(status & mym::mstatus::mpp, mym::mstatus::mpp) << "the trap came from M-mode";
    m.step();
    status = m.machine.read_csr(0, mym::csr::mstatus);
    EXPECT_NE(status & mym::mstatus::mie, 0u);
    EXPECT_EQ(m.hart.pc, ram_base);
}

TEST(Interpreter, VectorsInterruptsOnly) {
    TestMachine m({rv::ecall});
    m.hart.mtvec = trap_handler | 1;
    m.step();
    EXPECT_EQ(m.hart.pc, trap_handler) << "exceptions go to the base";
    m.hart.take_interrupt(mym::interrupt::mti);
    EXPECT_EQ(m.hart.pc, trap_handler + u64{4} * 7);
    EXPECT_EQ(m.hart.mcause, mym::cause::interrupt_flag | 7);
}

// BEH-ARCH-007: a trap inside a trap handler is delivered like any other.
TEST(Interpreter, TrapsInsideTrapHandlersAreDelivered) {
    TestMachine m({rv::ecall});
    m.hart.mtvec = 0x10; // nothing there: every fetch faults
    m.step(5);
    EXPECT_EQ(m.hart.mcause, mym::cause::fetch_access);
    EXPECT_EQ(m.hart.pc, 0x10u);
}

TEST(Interpreter, ExecutesCompressedInstructions) {
    // c.li a0, 5 ; c.addi a0, 1 ; c.mv a1, a0 ; c.jr ra
    TestMachine m({0x0505'4515, 0x8082'85aa});
    m.hart.x[ra] = ram_base + 0x100;
    m.step(4);
    EXPECT_EQ(m.hart.x[a0], 6u);
    EXPECT_EQ(m.hart.x[a1], 6u);
    EXPECT_EQ(m.hart.pc, ram_base + 0x100);
    EXPECT_EQ(m.hart.retired(), 4u);
}

TEST(Interpreter, ReportsIllegalCompressedInstructionsByTheir16Bits) {
    TestMachine m({0x0000'0000});
    m.hart.mtvec = trap_handler;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::illegal_instruction);
    EXPECT_EQ(m.hart.mtval, 0u);
}

// IMP-MEM-001, IMP-MEM-002: an access the TLB cannot serve takes the slow path.
TEST(Interpreter, ExecutesAnInstructionThatStraddlesPages) {
    TestMachine m({jal(zero, 0xffe)});
    load_program(m.machine, {li(a0, 42)}, ram_base + 0xffe);
    m.step(2);
    EXPECT_EQ(m.hart.x[a0], 42u);
    EXPECT_EQ(m.hart.pc, ram_base + 0x1002);
}

TEST(Interpreter, DividesAsSpecifiedAtTheEdges) {
    constexpr u64 min = u64{1} << 63;
    TestMachine m(
        {op(1, 4, a2, a0, a1), op(1, 6, a3, a0, a1), op(1, 5, a4, a0, a1), op(1, 7, a5, a0, a1)});
    // Division by zero.
    m.hart.x[a0] = 7;
    m.hart.x[a1] = 0;
    m.step(4);
    EXPECT_EQ(m.hart.x[a2], ~u64{0});
    EXPECT_EQ(m.hart.x[a3], 7u);
    EXPECT_EQ(m.hart.x[a4], ~u64{0});
    EXPECT_EQ(m.hart.x[a5], 7u);
    // Signed overflow.
    m.hart.pc = ram_base;
    m.hart.x[a0] = min;
    m.hart.x[a1] = ~u64{0};
    m.step(2);
    EXPECT_EQ(m.hart.x[a2], min);
    EXPECT_EQ(m.hart.x[a3], 0u);
}

TEST(Interpreter, MultipliesHigh) {
    TestMachine m({op(1, 1, a2, a0, a1), op(1, 2, a3, a0, a1), op(1, 3, a4, a0, a1)});
    m.hart.x[a0] = ~u64{0}; // -1, or 2^64 - 1
    m.hart.x[a1] = ~u64{0};
    m.step(3);
    EXPECT_EQ(m.hart.x[a2], 0u);          // -1 * -1 = 1
    EXPECT_EQ(m.hart.x[a3], ~u64{0});     // -1 * (2^64 - 1)
    EXPECT_EQ(m.hart.x[a4], ~u64{0} - 1); // (2^64 - 1)^2
}

TEST(Interpreter, ExecutesBitManipulation) {
    TestMachine m({
        op(0x10, 2, a2, a0, a1),                                    // sh1add
        mym::encode::i_type(0x600, a0, 1, a3, mym::opcode::op_imm), // clz
        mym::encode::i_type(0x6b8, a0, 5, a4, mym::opcode::op_imm), // rev8
        op(0x05, 1, a5, a0, a1),                                    // clmul
        op(0x24, 5, s0, a0, a1),                                    // bext
        op32(0x04, 0, s1, a0, a1),                                  // add.uw
    });
    m.hart.x[a0] = 0x0000'0001'0000'00f0;
    m.hart.x[a1] = 5;
    m.step(6);
    EXPECT_EQ(m.hart.x[a2], 0x0000'0002'0000'01e5u);
    EXPECT_EQ(m.hart.x[a3], 31u);
    EXPECT_EQ(m.hart.x[a4], 0xf000'0000'0100'0000u);
    EXPECT_EQ(m.hart.x[a5], 0x0000'0005'0000'0330u);
    EXPECT_EQ(m.hart.x[s0], 1u);
    EXPECT_EQ(m.hart.x[s1], 0xf5u);
}

// BEH-ATOM-001: AMOs read, combine and write in one step.
TEST(Interpreter, ExecutesAtomicMemoryOperations) {
    TestMachine m({amo(0x00, 3, a2, a0, a1), amo(0x01, 2, a3, a0, a1), amo(0x14, 2, a4, a0, a1)});
    m.hart.x[a0] = ram_base + 0x100;
    m.hart.x[a1] = 5;
    m.write64(ram_base + 0x100, 0xffff'ffff'ffff'fff0);
    m.step();
    EXPECT_EQ(m.hart.x[a2], 0xffff'ffff'ffff'fff0u);
    EXPECT_EQ(m.read64(ram_base + 0x100), 0xffff'ffff'ffff'fff5u);
    m.step(); // amoswap.w
    EXPECT_EQ(m.hart.x[a3], 0xffff'ffff'ffff'fff5u);
    EXPECT_EQ(m.read64(ram_base + 0x100), 0xffff'ffff'0000'0005u);
    m.hart.x[a1] = static_cast<u64>(-1);
    m.step(); // amomax.w of 5 and -1
    EXPECT_EQ(m.read64(ram_base + 0x100), 0xffff'ffff'0000'0005u);
}

// BEH-ARCH-014: atomics need RAM.
TEST(Interpreter, AtomicsTrapWhenMisalignedOrOutsideRam) {
    TestMachine m({amo(0x00, 3, a2, a0, a1), amo(0x02, 2, a2, a0, 0)});
    m.hart.mtvec = trap_handler;
    m.hart.x[a0] = ram_base + 0x101;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::store_misaligned);
    EXPECT_EQ(m.hart.mtval, ram_base + 0x101);
    m.hart.pc = ram_base + 4;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::load_misaligned);
    m.hart.pc = ram_base;
    m.hart.x[a0] = mym::platform::uart_base;
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::store_access);
}

// BEH-ATOM-002, BEH-ATOM-003.
TEST(Interpreter, StoreConditionalNeedsAMatchingReservation) {
    const u32 lr_d = amo(0x02, 3, a2, a0, 0);
    const u32 sc_d = amo(0x03, 3, a3, a0, a1);
    TestMachine m({sc_d, lr_d, sc_d, sc_d, lr_d, sc_d, lr_d, rv::ecall, sc_d, lr_d, sc_d});
    m.hart.mtvec = ram_base + 32; // the trap returns to the instruction after the ecall
    m.hart.x[a0] = ram_base + 0x100;
    m.hart.x[a1] = 77;

    m.step(); // no reservation
    EXPECT_EQ(m.hart.x[a3], 1u);
    EXPECT_EQ(m.read64(ram_base + 0x100), 0u);

    m.step(2); // reserved, then stored
    EXPECT_EQ(m.hart.x[a3], 0u);
    EXPECT_EQ(m.read64(ram_base + 0x100), 77u);

    m.step(); // the reservation was used up
    EXPECT_EQ(m.hart.x[a3], 1u);

    m.step(); // reserve, then another address
    m.hart.x[a0] = ram_base + 0x108;
    m.step();
    EXPECT_EQ(m.hart.x[a3], 1u);
    EXPECT_EQ(m.read64(ram_base + 0x108), 0u);

    m.step(3); // reserve, trap, store-conditional: the trap cleared it
    EXPECT_EQ(m.hart.x[a3], 1u);

    // The value changed under the reservation: the comparison fails.
    m.step();
    m.write64(ram_base + 0x108, 5);
    m.step();
    EXPECT_EQ(m.hart.x[a3], 1u);
    EXPECT_EQ(m.read64(ram_base + 0x108), 5u);
}

// BEH-ISA-001, BEH-ARCH-002, BEH-ARCH-003.
TEST(Csr, ReportsAFixed64BitLittleEndianMachine) {
    TestMachine m({nop()});
    const u64 misa = m.machine.read_csr(0, mym::csr::misa);
    EXPECT_EQ(misa >> 62, 2u) << "MXL is 64 bits";
    m.machine.write_csr(0, mym::csr::misa, 0);
    EXPECT_EQ(m.machine.read_csr(0, mym::csr::misa), misa) << "misa is read-only (BEH-ISA-005)";

    m.machine.write_csr(0, mym::csr::mstatus, ~u64{0});
    const u64 status = m.machine.read_csr(0, mym::csr::mstatus);
    EXPECT_EQ(status & (u64{1} << 37), 0u) << "MBE reads as zero";
    EXPECT_EQ(status & (u64{1} << 36), 0u) << "SBE reads as zero";
    EXPECT_EQ(status & (u64{1} << 6), 0u) << "UBE reads as zero";

    EXPECT_EQ(m.machine.read_csr(0, mym::csr::mhpmcounter3), 0u);
    EXPECT_EQ(m.machine.read_csr(0, mym::csr::hpmcounter31), 0u);
    m.machine.write_csr(0, mym::csr::mhpmcounter3, 5);
    EXPECT_EQ(m.machine.read_csr(0, mym::csr::mhpmcounter3), 0u);
}

// BEH-ARCH-003: cycle and instret both count retired instructions.
TEST(Csr, CountsRetiredInstructions) {
    TestMachine m({nop(), nop(), rv::ecall, csrr(a0, mym::csr::minstret), csrr(a1, mym::csr::cycle),
                   li(a2, 100), csrw(mym::csr::minstret, a2), csrr(a3, mym::csr::instret)});
    m.hart.mtvec = ram_base + 12;
    m.step(5);
    EXPECT_EQ(m.hart.x[a0], 2u) << "the trap did not retire";
    EXPECT_EQ(m.hart.x[a1], 3u);
    m.step(3);
    EXPECT_EQ(m.hart.x[a3], 100u) << "a write takes the place of that instruction's increment";
}

// BEH-ARCH-006: there are no debug triggers, and the guest can tell.
TEST(Csr, ReportsNoDebugTriggers) {
    TestMachine m({nop()});
    for (const u32 address :
         {mym::csr::tselect, mym::csr::tdata1, mym::csr::tdata2, mym::csr::tdata3}) {
        m.machine.write_csr(0, address, ~u64{0});
        EXPECT_EQ(m.machine.read_csr(0, address), 0u) << std::hex << address;
    }
}

TEST(Csr, LegalisesWrites) {
    TestMachine m({nop()});
    m.machine.write_csr(0, mym::csr::mtvec, 0x8000'0003);
    EXPECT_EQ(m.machine.read_csr(0, mym::csr::mtvec), 0x8000'0001u);
    m.machine.write_csr(0, mym::csr::mepc, 0x8000'0003);
    EXPECT_EQ(m.machine.read_csr(0, mym::csr::mepc), 0x8000'0002u);
    m.machine.write_csr(0, mym::csr::mie, ~u64{0});
    EXPECT_EQ(m.machine.read_csr(0, mym::csr::mie), 0xaaau);
    m.machine.write_csr(0, mym::csr::mscratch, 0x1234);
    EXPECT_EQ(m.machine.read_csr(0, mym::csr::mscratch), 0x1234u);
}

TEST(Csr, SetAndClearOnlyWriteWhenAskedTo) {
    // csrrs and csrrc with x0 read a read-only CSR without trapping.
    TestMachine m({csrrs(a0, mym::csr::mhartid, zero), csrrc(a0, mym::csr::mhartid, zero),
                   csrrsi(a0, mym::csr::mscratch, 5), csrrwi(a1, mym::csr::mscratch, 3)});
    m.step(4);
    EXPECT_EQ(m.hart.mcause, 0u);
    EXPECT_EQ(m.hart.x[a1], 5u);
    EXPECT_EQ(m.hart.mscratch, 3u);
}

// BEH-ISA-006: landing pads behave as ratified; the enable bit is clear at reset.
class LandingPad : public ::testing::Test {
protected:
    static constexpr u64 target = ram_base + 0x100;

    /// Completes a machine whose program is `jalr ra, via`: the jump goes to
    /// `target`, which holds `at_target`, and landing pads are enabled.
    static void arrange(TestMachine& m, u32 via, u32 at_target) {
        load_program(m.machine, {at_target, li(a0, 1)}, target);
        m.hart.mtvec = trap_handler;
        m.hart.x[via] = target;
        m.machine.write_csr(0, mym::csr::mseccfg, mym::mseccfg_mlpe);
    }
};

TEST_F(LandingPad, IsNotRequiredAtReset) {
    TestMachine m({jalr(ra, a0, 0)});
    load_program(m.machine, {li(a0, 1)}, target);
    EXPECT_EQ(m.machine.read_csr(0, mym::csr::mseccfg), 0u);
    m.hart.x[a0] = target;
    m.step(2);
    EXPECT_EQ(m.hart.x[a0], 1u);
    EXPECT_EQ(m.hart.mcause, 0u);
}

TEST_F(LandingPad, IsAcceptedWhereExpected) {
    TestMachine m({jalr(ra, a0, 0)});
    arrange(m, a0, lpad(0));
    m.step();
    EXPECT_TRUE(m.hart.landing_pad_expected);
    m.step(2);
    EXPECT_FALSE(m.hart.landing_pad_expected);
    EXPECT_EQ(m.hart.x[a0], 1u);
    EXPECT_EQ(m.hart.mcause, 0u);
}

TEST_F(LandingPad, MissingOneIsASoftwareCheckException) {
    TestMachine m({jalr(ra, a0, 0)});
    arrange(m, a0, nop());
    m.step(2);
    EXPECT_EQ(m.hart.mcause, mym::cause::software_check);
    EXPECT_EQ(m.hart.mtval, mym::landing_pad_fault);
    EXPECT_EQ(m.hart.mepc, target);
    EXPECT_FALSE(m.hart.landing_pad_expected);
    EXPECT_NE(m.machine.read_csr(0, mym::csr::mstatus) & mym::mstatus::mpelp, 0u);
}

TEST_F(LandingPad, LabelMustMatchX7) {
    TestMachine wrong({jalr(ra, a0, 0)});
    arrange(wrong, a0, lpad(0x12345));
    wrong.hart.x[t2] = 0x54321000;
    wrong.step(2);
    EXPECT_EQ(wrong.hart.mcause, mym::cause::software_check);

    TestMachine right({jalr(ra, a0, 0)});
    arrange(right, a0, lpad(0x12345));
    right.hart.x[t2] = 0x1234'5abc;
    right.step(3);
    EXPECT_EQ(right.hart.mcause, 0u);
    EXPECT_EQ(right.hart.x[a0], 1u);
}

TEST_F(LandingPad, IsNotExpectedAfterReturnsOrGuardedJumps) {
    for (const u32 via : {ra, t0, t2}) {
        TestMachine m({jalr(ra, via, 0)});
        arrange(m, via, nop());
        m.step(3);
        EXPECT_EQ(m.hart.mcause, 0u) << "x" << via;
        EXPECT_EQ(m.hart.x[a0], 1u) << "x" << via;
    }
}

TEST_F(LandingPad, MustBeFourByteAligned) {
    TestMachine m({jalr(ra, a0, 0)});
    load_program(m.machine, {nop(), lpad(0)}, target - 2);
    // Put a landing pad at an address that is only two-byte aligned.
    m.hart.mtvec = trap_handler;
    m.hart.x[a0] = target + 2;
    m.machine.write_csr(0, mym::csr::mseccfg, mym::mseccfg_mlpe);
    m.step(2);
    EXPECT_EQ(m.hart.mcause, mym::cause::software_check);
}

TEST_F(LandingPad, ExpectationSurvivesATrapAndReturn) {
    // The jump lands on something unfetchable; the handler points mepc at a
    // real landing pad and returns, and the expectation is still in force.
    TestMachine m({jalr(ra, a0, 0)});
    load_program(m.machine, {csrw(mym::csr::mepc, a1), rv::mret}, trap_handler);
    load_program(m.machine, {nop()}, target);
    m.hart.mtvec = trap_handler;
    m.hart.x[a0] = 0x1000;
    m.hart.x[a1] = target;
    m.machine.write_csr(0, mym::csr::mseccfg, mym::mseccfg_mlpe);
    m.step(2);
    EXPECT_EQ(m.hart.mcause, mym::cause::fetch_access);
    EXPECT_FALSE(m.hart.landing_pad_expected) << "cleared on trap entry";
    m.step(2);
    EXPECT_TRUE(m.hart.landing_pad_expected) << "restored by mret";
    m.step();
    EXPECT_EQ(m.hart.mcause, mym::cause::software_check);
}
