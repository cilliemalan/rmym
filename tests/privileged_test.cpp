// Privilege modes, trap delegation, Sv39 paging, PMP, the supervisor timer and
// the CSRs that go with them (BEH-ISA-003).

#include "core/error.hpp"
#include "guest_code.hpp"

#include <gtest/gtest.h>

using namespace rv;
using mym::Access;
using mym::u64;
using mymtest::load_program;
using mymtest::PageTables;
using mymtest::ram_base;
using mymtest::TestMachine;

namespace {

namespace csr = mym::csr;
namespace cause = mym::cause;
namespace status = mym::mstatus;
namespace mode = mym::privilege;

constexpr u64 machine_handler = ram_base + 0x400;
constexpr u64 supervisor_handler = ram_base + 0x500;
constexpr u64 tables = ram_base + 0x8'0000;
constexpr u64 data_page = ram_base + 0x4'0000;
/// A virtual address that is not also a physical address of RAM.
constexpr u64 mapped = 0x4000'1000;

/// A machine with both trap vectors set and every PMP entry open to S and U.
struct Privileged : TestMachine {
    explicit Privileged(std::initializer_list<mym::u32> words) : TestMachine(words) {
        hart.mtvec = machine_handler;
        hart.stvec = supervisor_handler;
        open_pmp();
    }

    /// One PMP entry that lets every mode do anything anywhere.
    void open_pmp() {
        hart.pmpaddr[0] = ~u64{0} >> 10;
        hart.pmpcfg[0] = mym::pmp::a_napot | mym::pmp::r | mym::pmp::w | mym::pmp::x;
        hart.context_changed();
    }

    /// Turns paging on with the program's first page mapped where it is.
    PageTables paged(u64 code_flags = PageTables::kernel) {
        PageTables pages(*this, tables);
        pages.map(ram_base, ram_base, code_flags);
        hart.satp = pages.satp();
        hart.context_changed();
        return pages;
    }
};

} // namespace

// --- Modes and traps ------------------------------------------------------------

TEST(Privilege, ResetsToMachineMode) {
    TestMachine m({nop()});
    EXPECT_EQ(m.hart.privilege, mode::machine); // BEH-BOOT-002
    const u64 misa = m.machine.read_csr(0, csr::misa);
    EXPECT_NE(misa & (1u << 18), 0u) << "S";
    EXPECT_NE(misa & (1u << 20), 0u) << "U";
    const u64 mstatus = m.machine.read_csr(0, csr::mstatus);
    EXPECT_EQ((mstatus >> 32) & 0xf, 0xau) << "SXL and UXL are 64 bits (BEH-ISA-001)";
}

TEST(Privilege, MretEntersTheModeInMpp) {
    for (const u64 target : {u64{mode::user}, u64{mode::supervisor}, u64{mode::machine}}) {
        Privileged m({rv::mret});
        m.machine.write_csr(0, csr::mstatus, (target << 11) | status::mprv | status::mpie);
        m.hart.mepc = ram_base + 0x40;
        m.step();
        EXPECT_EQ(m.hart.privilege, target);
        EXPECT_EQ(m.hart.pc, ram_base + 0x40);
        const u64 after = m.machine.read_csr(0, csr::mstatus);
        EXPECT_EQ(after & status::mpp, 0u) << "MPP becomes U";
        EXPECT_NE(after & status::mie, 0u) << "MIE takes MPIE";
        EXPECT_EQ((after & status::mprv) != 0, target == mode::machine)
            << "leaving M-mode clears MPRV";
    }
}

TEST(Privilege, MppCannotHoldTheReservedMode) {
    TestMachine m({nop()});
    m.machine.write_csr(0, csr::mstatus, u64{2} << 11);
    EXPECT_EQ(m.machine.read_csr(0, csr::mstatus) & status::mpp, 0u);
}

TEST(Privilege, EnvironmentCallCauseNamesTheMode) {
    for (const mym::u32 from : {mode::user, mode::supervisor, mode::machine}) {
        Privileged m({rv::ecall});
        m.enter(from);
        m.step();
        EXPECT_EQ(m.hart.mcause, cause::user_ecall + from);
        EXPECT_EQ(m.hart.privilege, mode::machine);
        EXPECT_EQ((m.hart.mstatus & status::mpp) >> 11, from) << "MPP records the mode";
    }
}

TEST(Privilege, DelegatedExceptionsAreTakenInSupervisorMode) {
    Privileged m({rv::ecall});
    load_program(m.machine, {rv::sret}, supervisor_handler);
    m.machine.write_csr(0, csr::medeleg, u64{1} << cause::user_ecall);
    m.machine.write_csr(0, csr::sstatus, status::sie);
    m.enter(mode::user);
    m.step();
    EXPECT_EQ(m.hart.privilege, mode::supervisor);
    EXPECT_EQ(m.hart.pc, supervisor_handler);
    EXPECT_EQ(m.hart.scause, cause::user_ecall);
    EXPECT_EQ(m.hart.sepc, ram_base);
    EXPECT_EQ(m.hart.mcause, 0u);
    u64 sstatus = m.machine.read_csr(0, csr::sstatus);
    EXPECT_EQ(sstatus & status::sie, 0u);
    EXPECT_NE(sstatus & status::spie, 0u);
    EXPECT_EQ(sstatus & status::spp, 0u) << "it came from U-mode";

    m.step(); // sret
    EXPECT_EQ(m.hart.privilege, mode::user);
    EXPECT_EQ(m.hart.pc, ram_base);
    sstatus = m.machine.read_csr(0, csr::sstatus);
    EXPECT_NE(sstatus & status::sie, 0u);
}

// BEH-ARCH-010: what can be delegated, and what cannot.
TEST(Privilege, MachineModeTrapsAreNeverDelegated) {
    Privileged m({rv::ebreak});
    m.machine.write_csr(0, csr::medeleg, ~u64{0});
    m.step();
    EXPECT_EQ(m.hart.privilege, mode::machine);
    EXPECT_EQ(m.hart.mcause, cause::breakpoint);
    EXPECT_EQ(m.machine.read_csr(0, csr::medeleg) & (u64{1} << cause::machine_ecall), 0u)
        << "an M-mode environment call cannot be delegated";
}

// BEH-ARCH-011 for WFI; the rest is as the privileged specification has it.
TEST(Privilege, PrivilegedInstructionsAreIllegalBelowTheirMode) {
    struct Case {
        mym::u32 word;
        mym::u32 from;
        u64 mstatus;
        bool legal;
    };
    const Case cases[] = {
        {rv::mret, mode::supervisor, 0, false},
        {rv::mret, mode::user, 0, false},
        {rv::sret, mode::user, 0, false},
        {rv::sret, mode::supervisor, 0, true},
        {rv::sret, mode::supervisor, status::tsr, false},
        {rv::sret, mode::machine, status::tsr, true},
        {rv::wfi, mode::user, 0, false},
        {rv::wfi, mode::supervisor, 0, true},
        {rv::wfi, mode::supervisor, status::tw, false},
        {rv::sfence_vma, mode::user, 0, false},
        {rv::sfence_vma, mode::supervisor, 0, true},
        {rv::sfence_vma, mode::supervisor, status::tvm, false},
        {csrr(a0, csr::satp), mode::supervisor, 0, true},
        {csrr(a0, csr::satp), mode::supervisor, status::tvm, false},
        {csrr(a0, csr::sstatus), mode::user, 0, false},
        {csrr(a0, csr::mstatus), mode::supervisor, 0, false},
        {csrr(a0, csr::sstatus), mode::supervisor, 0, true},
    };
    for (const Case& c : cases) {
        Privileged m({c.word});
        m.machine.write_csr(0, csr::mstatus, c.mstatus);
        m.enter(c.from);
        m.step();
        EXPECT_EQ(m.hart.mcause == cause::illegal_instruction, !c.legal)
            << std::hex << c.word << " from mode " << c.from << " with mstatus " << c.mstatus;
    }
}

// BEH-ARCH-003: the counters are readable below M-mode only where enabled.
TEST(Privilege, CounterEnablesGateTheCounters) {
    const auto traps = [](mym::u32 from, u64 mcounteren, u64 scounteren) {
        Privileged m({csrr(a0, csr::instret)});
        m.machine.write_csr(0, csr::mcounteren, mcounteren);
        m.machine.write_csr(0, csr::scounteren, scounteren);
        m.enter(from);
        m.step();
        return m.hart.mcause == cause::illegal_instruction;
    };
    EXPECT_TRUE(traps(mode::supervisor, 0, 0));
    EXPECT_FALSE(traps(mode::supervisor, 4, 0));
    EXPECT_TRUE(traps(mode::user, 4, 0));
    EXPECT_TRUE(traps(mode::user, 0, 4));
    EXPECT_FALSE(traps(mode::user, 4, 4));
    EXPECT_FALSE(traps(mode::machine, 0, 0));
}

TEST(Privilege, SupervisorStatusIsAViewOfMachineStatus) {
    TestMachine m({nop()});
    m.machine.write_csr(0, csr::mstatus, status::mie | status::sie | status::sum | status::tvm);
    const u64 sstatus = m.machine.read_csr(0, csr::sstatus);
    EXPECT_NE(sstatus & status::sie, 0u);
    EXPECT_NE(sstatus & status::sum, 0u);
    EXPECT_EQ(sstatus & (status::mie | status::tvm), 0u) << "M-mode fields are hidden";
    m.machine.write_csr(0, csr::sstatus, ~u64{0} & ~status::fs);
    const u64 mstatus = m.machine.read_csr(0, csr::mstatus);
    EXPECT_NE(mstatus & status::mie, 0u) << "a write to sstatus leaves M-mode fields alone";
    EXPECT_NE(mstatus & status::tvm, 0u);
    EXPECT_NE(mstatus & status::mxr, 0u);
    EXPECT_EQ(mstatus & status::mprv, 0u);
}

// --- Interrupts -----------------------------------------------------------------

// BEH-ARCH-010: only the three supervisor interrupts can be delegated.
TEST(Privilege, SupervisorInterruptEnablesFollowDelegation) {
    TestMachine m({nop()});
    m.machine.write_csr(0, csr::mie, ~u64{0});
    EXPECT_EQ(m.machine.read_csr(0, csr::sie), 0u) << "nothing is delegated yet";
    m.machine.write_csr(0, csr::mideleg, ~u64{0});
    EXPECT_EQ(m.machine.read_csr(0, csr::mideleg), 0x222u);
    EXPECT_EQ(m.machine.read_csr(0, csr::sie), 0x222u);
    m.machine.write_csr(0, csr::sie, 0);
    EXPECT_EQ(m.machine.read_csr(0, csr::mie), 0x888u) << "sie reaches only delegated bits";

    m.machine.write_csr(0, csr::sip, ~u64{0});
    EXPECT_EQ(m.machine.read_csr(0, csr::sip), 0x2u) << "only SSIP is the supervisor's to set";
    m.machine.write_csr(0, csr::mip, 0x222);
    EXPECT_EQ(m.machine.read_csr(0, csr::mip) & 0x222, 0x222u);
}

TEST(Privilege, DelegatedInterruptIsTakenInSupervisorModeWhenEnabledThere) {
    Privileged m({nop(), nop(), nop()});
    m.machine.write_csr(0, csr::mideleg, mym::interrupt::ssi);
    m.machine.write_csr(0, csr::mie, mym::interrupt::ssi);
    m.machine.write_csr(0, csr::mip, mym::interrupt::ssi);

    m.step(); // in M-mode a delegated interrupt waits, whatever mstatus.MIE says
    EXPECT_EQ(m.hart.pc, ram_base + 4);
    m.enter(mode::supervisor);
    m.step(); // and in S-mode it waits for sstatus.SIE
    EXPECT_EQ(m.hart.pc, ram_base + 8);
    m.machine.write_csr(0, csr::sstatus, status::sie);
    m.step();
    EXPECT_EQ(m.hart.pc, supervisor_handler);
    EXPECT_EQ(m.hart.scause, cause::interrupt_flag | mym::interrupt::supervisor_software);
    EXPECT_NE(m.hart.mstatus & status::spp, 0u);
}

TEST(Privilege, MachineInterruptPreemptsLowerModesRegardlessOfMie) {
    Privileged m({nop()});
    m.machine.write_csr(0, csr::mie, mym::interrupt::msi);
    m.hart.msip = true;
    m.enter(mode::user);
    m.step();
    EXPECT_EQ(m.hart.privilege, mode::machine);
    EXPECT_EQ(m.hart.mcause, cause::interrupt_flag | mym::interrupt::machine_software);
}

TEST(Privilege, MachineInterruptsComeBeforeDelegatedOnes) {
    Privileged m({nop()});
    m.machine.write_csr(0, csr::mideleg, mym::interrupt::supervisor);
    m.machine.write_csr(0, csr::mie, ~u64{0});
    m.machine.write_csr(0, csr::mip, mym::interrupt::supervisor);
    m.hart.mtimecmp = 0; // the machine timer is pending from the start
    m.enter(mode::user);
    m.step();
    EXPECT_EQ(m.hart.mcause, cause::interrupt_flag | mym::interrupt::machine_timer);
    m.machine.write_csr(0, csr::mie, mym::interrupt::supervisor);
    m.enter(mode::user);
    m.step();
    EXPECT_EQ(m.hart.scause, cause::interrupt_flag | mym::interrupt::supervisor_external)
        << "external before software before timer";
}

// BEH-ISA-003: Sstc. The supervisor timer is a comparator of its own once
// M-mode enables it.
TEST(Privilege, SupervisorTimerComparatorRaisesItsInterrupt) {
    Privileged m({spin()});
    m.hart.mtimecmp = ~u64{0};
    m.machine.write_csr(0, csr::mideleg, mym::interrupt::sti);
    m.machine.write_csr(0, csr::mie, mym::interrupt::sti);
    m.machine.write_csr(0, csr::stimecmp, 3);
    m.machine.write_csr(0, csr::sstatus, status::sie);
    m.enter(mode::supervisor);

    m.machine.run(10);
    EXPECT_EQ(m.hart.scause, 0u) << "without menvcfg.STCE stimecmp does nothing";
    m.enter(mode::machine);
    m.machine.write_csr(0, csr::mip, mym::interrupt::sti);
    EXPECT_NE(m.machine.read_csr(0, csr::mip) & mym::interrupt::sti, 0u)
        << "and STIP is M-mode's to write";
    m.machine.write_csr(0, csr::mip, 0);

    m.machine.write_csr(0, csr::menvcfg, mym::envcfg::stce);
    m.machine.write_csr(0, csr::stimecmp, m.hart.mtime() + 5);
    m.machine.write_csr(0, csr::mip, mym::interrupt::sti);
    EXPECT_EQ(m.machine.read_csr(0, csr::mip) & mym::interrupt::sti, 0u)
        << "with STCE the bit follows the comparator only";
    m.enter(mode::supervisor);
    const u64 deadline = (m.hart.mtime() + 5) * 100;
    m.machine.run(10);
    EXPECT_EQ(m.hart.scause, cause::interrupt_flag | mym::interrupt::supervisor_timer);
    EXPECT_EQ(m.hart.sepc, ram_base);
    EXPECT_GE(m.hart.clock, deadline);
}

TEST(Privilege, SupervisorTimerRegisterNeedsEnabling) {
    const auto traps = [](u64 menvcfg, u64 mcounteren) {
        Privileged m({csrr(a0, csr::stimecmp)});
        m.machine.write_csr(0, csr::menvcfg, menvcfg);
        m.machine.write_csr(0, csr::mcounteren, mcounteren);
        m.enter(mode::supervisor);
        m.step();
        return m.hart.mcause == cause::illegal_instruction;
    };
    EXPECT_TRUE(traps(0, 2));
    EXPECT_TRUE(traps(mym::envcfg::stce, 0));
    EXPECT_FALSE(traps(mym::envcfg::stce, 2));
}

// BEH-TIME-005: a wait ends at the supervisor timer's deadline too.
TEST(Privilege, WaitJumpsToTheSupervisorTimerDeadline) {
    Privileged m({rv::wfi, spin()});
    m.hart.mtimecmp = ~u64{0};
    m.machine.write_csr(0, csr::menvcfg, mym::envcfg::stce);
    m.machine.write_csr(0, csr::mie, mym::interrupt::sti);
    m.machine.write_csr(0, csr::stimecmp, 7);
    const mym::RunResult result = m.machine.run(20);
    EXPECT_EQ(result.reason, mym::StopReason::budget_exhausted);
    EXPECT_FALSE(m.hart.waiting);
    EXPECT_EQ(m.hart.retired(), 1u + (20 - 7) * 100);
}

// --- Paging ---------------------------------------------------------------------

// BEH-ARCH-005: there are no address-space identifiers. BEH-ARCH-009: a mode
// other than Bare or Sv39 leaves satp unchanged.
TEST(Paging, SatpAcceptsBareAndSv39Only) {
    TestMachine m({nop()});
    m.machine.write_csr(0, csr::satp, (u64{8} << 60) | (u64{0xffff} << 44) | 0x1234);
    EXPECT_EQ(m.machine.read_csr(0, csr::satp), (u64{8} << 60) | 0x1234);
    m.machine.write_csr(0, csr::satp, (u64{9} << 60) | 0x5678);
    EXPECT_EQ(m.machine.read_csr(0, csr::satp), (u64{8} << 60) | 0x1234) << "Sv48 is refused";
    m.machine.write_csr(0, csr::satp, 0);
    EXPECT_EQ(m.machine.read_csr(0, csr::satp), 0u);
}

TEST(Paging, TranslatesThroughThreeLevels) {
    Privileged m({ld(a1, a0, 8), sd(a1, a0, 16), jalr(ra, a0, 0x100)});
    PageTables pages = m.paged();
    pages.map(mapped, data_page, PageTables::kernel);
    m.write64(data_page + 8, 0x1122'3344'5566'7788);
    load_program(m.machine, {li(a2, 7)}, data_page + 0x100);
    m.hart.x[a0] = mapped;
    m.enter(mode::supervisor);
    m.step(4);
    EXPECT_EQ(m.hart.mcause, 0u);
    EXPECT_EQ(m.hart.x[a1], 0x1122'3344'5566'7788u);
    EXPECT_EQ(m.read64(data_page + 16), 0x1122'3344'5566'7788u);
    EXPECT_EQ(m.hart.x[a2], 7u) << "it executed from the mapped page";
    EXPECT_EQ(m.hart.pc, mapped + 0x104);
}

TEST(Paging, TranslatesSuperpages) {
    Privileged m({ld(a1, a0, 0)});
    PageTables pages = m.paged();
    // A megapage whose 2 MiB cover all of this machine's RAM.
    pages.map(0x4020'0000, ram_base, PageTables::kernel, 1);
    m.write64(data_page + 0x18, 99);
    m.hart.x[a0] = 0x4020'0000 + (data_page - ram_base) + 0x18;
    m.enter(mode::supervisor);
    m.step();
    EXPECT_EQ(m.hart.x[a1], 99u);

    // A superpage whose physical address is not aligned to its size faults.
    Privileged n({ld(a1, a0, 0)});
    PageTables misaligned = n.paged();
    misaligned.map(0x4020'0000, ram_base + 0x1000, PageTables::kernel, 1);
    n.hart.x[a0] = 0x4020'0000;
    n.enter(mode::supervisor);
    n.step();
    EXPECT_EQ(n.hart.mcause, cause::load_page_fault);
}

// IMP-MEM-007: data accesses may use another mode's translations than fetches.
TEST(Paging, MachineModeIsNotTranslatedUnlessMprvSaysSo) {
    Privileged m({ld(a1, a0, 0), ld(a2, a3, 0)});
    PageTables pages = m.paged();
    pages.map(mapped, data_page, PageTables::kernel);
    m.write64(data_page, 42);
    m.hart.x[a0] = data_page; // a physical address: M-mode ignores satp
    m.hart.x[a3] = mapped;
    m.step();
    EXPECT_EQ(m.hart.x[a1], 42u);
    m.machine.write_csr(0, csr::mstatus, status::mprv | (u64{mode::supervisor} << 11));
    m.step();
    EXPECT_EQ(m.hart.mcause, 0u);
    EXPECT_EQ(m.hart.x[a2], 42u) << "data accesses use the mode in MPP; fetches do not";
}

TEST(Paging, FaultsReportTheCauseAndAddress) {
    // NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding): ordered for reading.
    struct Case {
        const char* what;
        mym::u32 word;
        u64 flags;
        mym::u32 from;
        u64 mstatus;
        u64 expected; // 0 for no fault
    };
    constexpr u64 v = PageTables::valid, r = PageTables::read, w = PageTables::write,
                  x = PageTables::execute, u = PageTables::user, a = PageTables::accessed,
                  d = PageTables::dirty;
    const mym::u32 load = ld(a1, a0, 0);
    const mym::u32 store = sd(a1, a0, 0);
    const mym::u32 jump = jalr(zero, a0, 0);
    const Case cases[] = {
        {"unmapped", load, 0, mode::supervisor, 0, cause::load_page_fault},
        {"unmapped store", store, 0, mode::supervisor, 0, cause::store_page_fault},
        {"read-only store", store, v | r | a | d, mode::supervisor, 0, cause::store_page_fault},
        {"read-only load", load, v | r | a, mode::supervisor, 0, 0},
        {"execute-only load", load, v | x | a, mode::supervisor, 0, cause::load_page_fault},
        {"execute-only load with MXR", load, v | x | a, mode::supervisor, status::mxr, 0},
        {"write without read is reserved", load, v | w | a | d, mode::supervisor, 0,
         cause::load_page_fault},
        // BEH-ARCH-004: accessed and dirty bits are never set by the machine.
        {"not accessed", load, v | r | w, mode::supervisor, 0, cause::load_page_fault},
        {"not dirty", store, v | r | w | a, mode::supervisor, 0, cause::store_page_fault},
        {"not dirty, load", load, v | r | w | a, mode::supervisor, 0, 0},
        {"user page from S", load, v | r | u | a, mode::supervisor, 0, cause::load_page_fault},
        {"user page from S with SUM", load, v | r | u | a, mode::supervisor, status::sum, 0},
        {"user page from U", load, v | r | u | a, mode::user, 0, 0},
        {"supervisor page from U", load, v | r | a, mode::user, 0, cause::load_page_fault},
    };
    for (const Case& c : cases) {
        Privileged m({c.word});
        PageTables pages = m.paged(PageTables::kernel | (c.from == mode::user ? u : 0));
        if (c.flags != 0) {
            pages.map(mapped, data_page, c.flags);
        }
        m.machine.write_csr(0, csr::mstatus, c.mstatus);
        m.hart.x[a0] = mapped + 0x10;
        m.enter(c.from);
        m.step();
        EXPECT_EQ(m.hart.mcause, c.expected) << c.what;
        if (c.expected != 0) {
            EXPECT_EQ(m.hart.mtval, mapped + 0x10) << c.what;
            EXPECT_EQ(m.hart.mepc, ram_base) << c.what;
        }
    }

    // Fetches: a page must be executable, and S-mode never executes user pages.
    const std::pair<u64, u64> fetches[] = {
        {v | r | a, cause::fetch_page_fault},
        {v | x | u | a, cause::fetch_page_fault},
        {v | x | a, 0},
    };
    for (const auto& [flags, expected] : fetches) {
        Privileged m({jump});
        PageTables pages = m.paged();
        pages.map(mapped, data_page, flags);
        load_program(m.machine, {nop()}, data_page);
        m.machine.write_csr(0, csr::mstatus, status::sum);
        m.hart.x[a0] = mapped;
        m.enter(mode::supervisor);
        m.step(2);
        EXPECT_EQ(m.hart.mcause, expected) << std::hex << flags;
        if (expected != 0) {
            EXPECT_EQ(m.hart.mtval, mapped);
        }
    }
}

TEST(Paging, AddressesMustBeCanonical) {
    Privileged m({ld(a1, a0, 0)});
    m.paged();
    m.hart.x[a0] = u64{1} << 39;
    m.enter(mode::supervisor);
    m.step();
    EXPECT_EQ(m.hart.mcause, cause::load_page_fault);
    EXPECT_EQ(m.hart.mtval, u64{1} << 39);
}

// BEH-ARCH-013, BEH-ARCH-014.
TEST(Paging, PageTablesOutsideRamAreAnAccessFault) {
    Privileged m({ld(a1, a0, 0)});
    m.hart.satp = (u64{8} << 60) | (0x5000'0000 >> 12);
    m.hart.context_changed();
    m.hart.x[a0] = mapped;
    m.enter(mode::supervisor);
    m.step();
    EXPECT_EQ(m.hart.mcause, cause::fetch_access) << "even the fetch cannot be translated";
}

// BEH-ARCH-001 under paging: an access may cross into a page mapped elsewhere.
// BEH-ARCH-013: a fault in the second page stores nothing in the first.
TEST(Paging, MisalignedAccessCrossesPages) {
    Privileged m({sd(a1, a0, 0), ld(a2, a0, 0), sd(a1, a3, 0)});
    PageTables pages = m.paged();
    pages.map(mapped, data_page, PageTables::kernel);
    pages.map(mapped + 0x1000, data_page + 0x3000, PageTables::kernel);
    pages.map(mapped + 0x5000, data_page + 0x5000, PageTables::kernel);
    m.hart.x[a0] = mapped + 0xffd;
    m.hart.x[a1] = 0x0807'0605'0403'0201;
    m.hart.x[a3] = mapped + 0x5ffc; // the page after it is not mapped
    m.enter(mode::supervisor);
    m.step(2);
    EXPECT_EQ(m.hart.x[a2], 0x0807'0605'0403'0201u);
    EXPECT_EQ(m.read64(data_page + 0xff8) >> 40, 0x03'0201u);
    EXPECT_EQ(m.read64(data_page + 0x3000) & 0xff'ffff'ffff, 0x08'0706'0504u);
    m.step();
    EXPECT_EQ(m.hart.mcause, cause::store_page_fault);
    EXPECT_EQ(m.hart.mtval, mapped + 0x6000) << "the first byte that faulted";
    EXPECT_EQ(m.read64(data_page + 0x5ff8), 0u) << "nothing was stored";
}

TEST(Paging, SfenceMakesAChangedMappingVisible) {
    Privileged m({ld(a1, a0, 0), rv::sfence_vma, ld(a2, a0, 0)});
    PageTables pages = m.paged();
    pages.map(mapped, data_page, PageTables::kernel);
    m.write64(data_page, 1);
    m.write64(data_page + 0x1000, 2);
    m.hart.x[a0] = mapped;
    m.enter(mode::supervisor);
    m.step();
    pages.map(mapped, data_page + 0x1000, PageTables::kernel);
    m.step(2);
    EXPECT_EQ(m.hart.x[a1], 1u);
    EXPECT_EQ(m.hart.x[a2], 2u);
}

// SUM is switched around every access an operating system makes to user
// memory, so it must take effect without any flush (IMP-MEM-007).
TEST(Paging, SumTakesEffectAtOnce) {
    Privileged m({ld(a1, a0, 0), csrrc(zero, csr::sstatus, a3), ld(a2, a0, 0)});
    PageTables pages = m.paged();
    pages.map(mapped, data_page, PageTables::kernel | PageTables::user);
    m.write64(data_page, 5);
    m.machine.write_csr(0, csr::mstatus, status::sum);
    m.hart.x[a0] = mapped;
    m.hart.x[a3] = status::sum;
    m.enter(mode::supervisor);
    m.step(3);
    EXPECT_EQ(m.hart.x[a1], 5u);
    EXPECT_EQ(m.hart.mcause, cause::load_page_fault);
}

// INT-DBG-010: translation for a debugger, which changes nothing.
TEST(Paging, TranslateReportsWhatAnAccessWouldDo) {
    Privileged m({nop()});
    PageTables pages = m.paged();
    pages.map(mapped, data_page, PageTables::valid | PageTables::read | PageTables::accessed);
    EXPECT_EQ(m.machine.translate(0, mapped + 0x123, Access::read), mapped + 0x123)
        << "M-mode is not translated";
    m.enter(mode::supervisor);
    EXPECT_EQ(m.machine.translate(0, mapped + 0x123, Access::read), data_page + 0x123);
    EXPECT_EQ(m.machine.translate(0, ram_base + 4, Access::execute), ram_base + 4);
    EXPECT_THROW(m.machine.translate(0, mapped, Access::write), mym::Error);
    EXPECT_THROW(m.machine.translate(0, mapped, Access::execute), mym::Error);
    EXPECT_THROW(m.machine.translate(0, mapped + 0x1000, Access::read), mym::Error);
    EXPECT_THROW(m.machine.translate(1, mapped, Access::read), mym::Error);
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): deliberate.
    EXPECT_THROW(m.machine.translate(0, mapped, static_cast<Access>(3)), mym::Error);
    EXPECT_EQ(m.hart.mcause, 0u);
}

// --- PMP ------------------------------------------------------------------------

// BEH-ARCH-008.
TEST(Pmp, WithNoEntriesOnlyMachineModeHasAccess) {
    TestMachine m({ld(a1, a0, 0), rv::mret});
    m.hart.mtvec = machine_handler;
    m.hart.x[a0] = data_page;
    m.step();
    EXPECT_EQ(m.hart.mcause, 0u);
    m.hart.mepc = ram_base;
    m.step(2); // mret to U-mode, then the fetch there
    EXPECT_EQ(m.hart.mcause, cause::fetch_access);
    EXPECT_EQ(m.hart.mtval, ram_base);
}

// BEH-ARCH-008: 16 entries, and what their registers hold.
TEST(Pmp, RegistersAreWarl) {
    TestMachine m({nop()});
    m.machine.write_csr(0, csr::pmpaddr0, ~u64{0});
    EXPECT_EQ(m.machine.read_csr(0, csr::pmpaddr0), (u64{1} << 54) - 1);
    m.machine.write_csr(0, csr::pmpcfg0, 0x7f'02); // entry 0: W without R; entry 1: all bits
    EXPECT_EQ(m.machine.read_csr(0, csr::pmpcfg0), 0x1f'00u);
    m.machine.write_csr(0, csr::pmpcfg2, u64{0x0f} << 56);
    EXPECT_EQ(m.machine.read_csr(0, csr::pmpcfg2), u64{0x0f} << 56);
    EXPECT_EQ(m.hart.pmpcfg[15], 0x0f);
    EXPECT_THROW(m.machine.read_csr(0, csr::pmpcfg0 + 1), mym::Error) << "no odd pmpcfg on RV64";
    // The 48 entries beyond the 16 implemented exist and are zero.
    m.machine.write_csr(0, csr::pmpaddr0 + 16, 5);
    EXPECT_EQ(m.machine.read_csr(0, csr::pmpaddr0 + 16), 0u);
    EXPECT_EQ(m.machine.read_csr(0, csr::pmpcfg0 + 4), 0u);
}

TEST(Pmp, LockedEntriesCannotBeChangedAndBindMachineMode) {
    TestMachine m({sd(a1, a0, 0), ld(a1, a0, 0)});
    m.hart.mtvec = machine_handler;
    m.machine.write_csr(0, csr::pmpaddr0, data_page >> 2);
    m.machine.write_csr(0, csr::pmpaddr0 + 1, (data_page + 0x1000) >> 2);
    m.machine.write_csr(0, csr::pmpcfg0, u64{mym::pmp::lock | mym::pmp::a_tor | mym::pmp::r} << 8);
    m.machine.write_csr(0, csr::pmpcfg0, 0);
    EXPECT_EQ(m.hart.pmpcfg[1], mym::pmp::lock | mym::pmp::a_tor | mym::pmp::r);
    m.machine.write_csr(0, csr::pmpaddr0 + 1, 0);
    m.machine.write_csr(0, csr::pmpaddr0, 0);
    EXPECT_EQ(m.hart.pmpaddr[1], (data_page + 0x1000) >> 2);
    EXPECT_EQ(m.hart.pmpaddr[0], data_page >> 2) << "the base of a locked range is locked too";

    m.hart.x[a0] = data_page + 8;
    m.step();
    EXPECT_EQ(m.hart.mcause, cause::store_access) << "a locked entry applies to M-mode";
    EXPECT_EQ(m.hart.mtval, data_page + 8);
    m.hart.pc = ram_base + 4;
    m.hart.mcause = 0;
    m.step();
    EXPECT_EQ(m.hart.mcause, 0u);
}

TEST(Pmp, EntriesMatchByRangeAndTheLowestNumberedWins) {
    // Entry 0: four bytes, read-only. Entry 1: the page around them,
    // read-write. Entry 2: everything, execute, for the program.
    const auto run = [](u64 address, mym::u32 word) {
        TestMachine m({word});
        m.hart.mtvec = machine_handler;
        m.hart.pmpaddr[0] = (data_page + 0x10) >> 2;
        m.hart.pmpcfg[0] = mym::pmp::a_na4 | mym::pmp::r;
        m.hart.pmpaddr[1] = (data_page >> 2) | 0x1ff;
        m.hart.pmpcfg[1] = mym::pmp::a_napot | mym::pmp::r | mym::pmp::w;
        m.hart.pmpaddr[2] = ~u64{0} >> 10;
        m.hart.pmpcfg[2] = mym::pmp::a_napot | mym::pmp::x;
        m.hart.x[a0] = address;
        m.enter(mode::user);
        m.step();
        return m.hart.mcause;
    };
    const mym::u32 load_word = load(2, a1, a0, 0);
    const mym::u32 store_word = sw(a1, a0, 0);
    EXPECT_EQ(run(data_page + 0x10, load_word), 0u);
    EXPECT_EQ(run(data_page + 0x10, store_word), cause::store_access);
    EXPECT_EQ(run(data_page + 0x14, store_word), 0u) << "the byte after the small entry";
    EXPECT_EQ(run(data_page + 0x0c, store_word), 0u);
    EXPECT_EQ(run(data_page + 0x0e, load_word), cause::load_access)
        << "an access must lie wholly inside the entry that matches its first byte";
    EXPECT_EQ(run(data_page + 0x1000, load_word), cause::load_access) << "execute-only beyond";
    EXPECT_EQ(run(data_page + 0xffe, load_word), cause::load_access) << "across the boundary";
}

// IMP-MEM-006: a page that a PMP entry divides is never cached, so an access
// to the open part does not open the rest.
TEST(Pmp, APageDividedByAnEntryIsNeverCached) {
    Privileged m({ld(a1, a0, 0x20), ld(a2, a0, 0x10), ld(a3, a0, 0x28), sd(a1, a0, 0x10)});
    m.hart.pmpaddr[0] = (data_page + 0x10) >> 2; // eight bytes of the page, no access
    m.hart.pmpaddr[1] = (data_page + 0x18) >> 2;
    m.hart.pmpcfg[0] = 0;
    m.hart.pmpcfg[1] = mym::pmp::a_tor;
    m.hart.pmpaddr[2] = ~u64{0} >> 10;
    m.hart.pmpcfg[2] = mym::pmp::a_napot | mym::pmp::r | mym::pmp::w | mym::pmp::x;
    m.hart.context_changed();
    m.write64(data_page + 0x20, 77);
    m.hart.x[a0] = data_page;
    m.enter(mode::supervisor);
    m.step();
    EXPECT_EQ(m.hart.x[a1], 77u);
    m.step();
    EXPECT_EQ(m.hart.mcause, cause::load_access);
    EXPECT_EQ(m.hart.mtval, data_page + 0x10);
    m.hart.mcause = 0;
    m.enter(mode::supervisor);
    m.hart.pc = ram_base + 8;
    m.step(2);
    EXPECT_EQ(m.hart.mcause, cause::store_access);
}

// BEH-ARCH-013: the walk reads page tables as S-mode.
TEST(Pmp, GuardsPageTableWalks) {
    Privileged m({ld(a1, a0, 0)});
    PageTables pages = m.paged();
    pages.map(mapped, data_page, PageTables::kernel);
    // Take the tables away from S-mode, leaving the code and data open.
    m.hart.pmpaddr[0] = (tables >> 2) | 0xfff; // 32 KiB of tables, no permissions
    m.hart.pmpcfg[0] = mym::pmp::a_napot;
    m.hart.pmpaddr[1] = ~u64{0} >> 10;
    m.hart.pmpcfg[1] = mym::pmp::a_napot | mym::pmp::r | mym::pmp::w | mym::pmp::x;
    m.hart.x[a0] = mapped;
    m.enter(mode::supervisor);
    m.step();
    EXPECT_EQ(m.hart.mcause, cause::fetch_access);
}

// --- Landing pads below M-mode ----------------------------------------------------

// BEH-ISA-006: each mode has its own enable, and a trap saves the expectation
// in the status bit of the mode that takes it.
TEST(Privilege, LandingPadsAreEnabledPerMode) {
    Privileged m({jalr(ra, a0, 0)});
    load_program(m.machine, {rv::sret}, supervisor_handler);
    m.machine.write_csr(0, csr::medeleg, u64{1} << cause::software_check);
    m.machine.write_csr(0, csr::mseccfg, mym::mseccfg_mlpe);
    m.hart.x[a0] = ram_base + 0x100;
    m.enter(mode::user);
    m.step(2);
    EXPECT_EQ(m.hart.scause, 0u) << "U-mode is governed by senvcfg, which is clear";

    m.hart.pc = ram_base;
    m.machine.write_csr(0, csr::senvcfg, mym::envcfg::lpe);
    m.enter(mode::user);
    m.step(2);
    EXPECT_EQ(m.hart.scause, cause::software_check);
    EXPECT_EQ(m.hart.stval, mym::landing_pad_fault);
    EXPECT_NE(m.hart.mstatus & status::spelp, 0u);
    m.step(); // sret restores the expectation
    EXPECT_TRUE(m.hart.landing_pad_expected);
    EXPECT_EQ(m.hart.mstatus & status::spelp, 0u);
}
