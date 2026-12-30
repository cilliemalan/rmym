// Device models and the bus, exercised directly.

#include "core/bus.hpp"
#include "core/devices/clint.hpp"
#include "core/devices/plic.hpp"
#include "core/devices/power.hpp"
#include "core/devices/uart.hpp"
#include "core/error.hpp"
#include "core/hart.hpp"
#include "core/platform.hpp"

#include <gtest/gtest.h>

using mym::u64;
using mym::u8;

namespace {

struct Fixture : ::testing::Test {
    mym::Bus bus{mym::platform::mib};
    mym::Hart hart{0, bus, 10};

    u64 read(mym::Device& device, u64 offset, unsigned size = 1) {
        u64 value = 0xdead;
        EXPECT_TRUE(device.read(hart, offset, size, value));
        return value;
    }
    void write(mym::Device& device, u64 offset, u64 value, unsigned size = 1) {
        EXPECT_TRUE(device.write(hart, offset, size, value));
    }
};

using UartTest = Fixture;
using ClintTest = Fixture;
using PowerTest = Fixture;
using BusTest = Fixture;
using PlicTest = Fixture;

} // namespace

// BEH-DEV-030: the registers a 16550 driver relies on.
TEST_F(UartTest, ReportsAnIdleTransmitterAndNoData) {
    mym::Uart uart;
    EXPECT_EQ(read(uart, 5), 0x60u);
    EXPECT_EQ(read(uart, 2), 0x01u) << "no interrupt pending";
    EXPECT_EQ(read(uart, 0), 0u) << "reading an empty receiver gives zero";
    EXPECT_FALSE(uart.interrupt_pending());
}

// BEH-DEV-031: bytes in order and without loss, both ways.
TEST_F(UartTest, CarriesBytesInOrder) {
    mym::Uart uart;
    for (const char c : {'x', 'y', 'z'}) {
        write(uart, 0, static_cast<u8>(c));
    }
    u8 out[8] = {};
    EXPECT_EQ(uart.take(out, 2), 2u);
    EXPECT_EQ(out[0], 'x');
    EXPECT_EQ(out[1], 'y');
    write(uart, 0, 'w');
    EXPECT_EQ(uart.take(out, 8), 2u);
    EXPECT_EQ(out[0], 'z');
    EXPECT_EQ(out[1], 'w');

    const u8 in[] = {1, 2, 3};
    uart.supply(in, 3);
    EXPECT_EQ(read(uart, 5), 0x61u);
    EXPECT_EQ(read(uart, 0), 1u);
    write(uart, 2, 0x07); // enable FIFOs and reset them: frontend bytes survive
    EXPECT_EQ(read(uart, 0), 2u);
    EXPECT_EQ(read(uart, 0), 3u);
    EXPECT_EQ(read(uart, 5), 0x60u);
}

TEST_F(UartTest, DivisorLatchSharesTheFirstTwoRegisters) {
    mym::Uart uart;
    write(uart, 3, 0x83); // DLAB with 8N1
    write(uart, 0, 0x12);
    write(uart, 1, 0x34);
    EXPECT_EQ(read(uart, 0), 0x12u);
    EXPECT_EQ(read(uart, 1), 0x34u);
    write(uart, 3, 0x03);
    EXPECT_EQ(read(uart, 1), 0u) << "the interrupt enables were not touched";
    u8 out[1];
    EXPECT_EQ(uart.take(out, 1), 0u) << "and nothing was transmitted";
    write(uart, 7, 0xa5);
    EXPECT_EQ(read(uart, 7), 0xa5u);
    EXPECT_EQ(read(uart, 3), 0x03u);
}

TEST_F(UartTest, RaisesReceiveAndTransmitInterrupts) {
    mym::Uart uart;
    write(uart, 1, 0x01); // receive interrupt
    EXPECT_FALSE(uart.interrupt_pending());
    const u8 in[] = {9};
    uart.supply(in, 1);
    EXPECT_TRUE(uart.interrupt_pending());
    EXPECT_EQ(read(uart, 2) & 0x0f, 0x04u);
    read(uart, 0);
    EXPECT_FALSE(uart.interrupt_pending());

    write(uart, 1, 0x02); // transmitter-empty interrupt: raised on enabling
    EXPECT_TRUE(uart.interrupt_pending());
    EXPECT_EQ(read(uart, 2) & 0x0f, 0x02u);
    EXPECT_FALSE(uart.interrupt_pending()) << "reading the cause acknowledged it";
    write(uart, 0, 'a');
    EXPECT_TRUE(uart.interrupt_pending());
}

TEST_F(UartTest, ResetKeepsUncollectedOutput) {
    mym::Uart uart;
    write(uart, 0, 'k');
    write(uart, 7, 0x55);
    const u8 in[] = {9};
    uart.supply(in, 1);
    uart.reset();
    EXPECT_EQ(read(uart, 7), 0u);
    EXPECT_EQ(read(uart, 5), 0x60u) << "the receive queue was cleared";
    u8 out[1] = {};
    EXPECT_EQ(uart.take(out, 1), 1u) << "INT-DEV-002";
    EXPECT_EQ(out[0], 'k');
}

TEST_F(UartTest, OnlyByteAccessIsAllowed) {
    mym::Uart uart;
    u64 value = 0;
    EXPECT_FALSE(uart.read(hart, 0, 4, value));
    EXPECT_FALSE(uart.write(hart, 0, 2, 0));
}

// BEH-DEV-010.
TEST_F(ClintTest, HoldsTheTimerComparatorInHalvesOrWhole) {
    mym::Clint clint;
    write(clint, 0x4000, 0x1122'3344'5566'7788, 8);
    EXPECT_EQ(hart.mtimecmp, 0x1122'3344'5566'7788u);
    EXPECT_EQ(read(clint, 0x4000, 4), 0x5566'7788u);
    EXPECT_EQ(read(clint, 0x4004, 4), 0x1122'3344u);
    write(clint, 0x4004, 0xaabb'ccdd, 4);
    EXPECT_EQ(read(clint, 0x4000, 8), 0xaabb'ccdd'5566'7788u);
}

// BEH-DEV-010, BEH-TIME-004.
TEST_F(ClintTest, TimeFollowsTheHartsClock) {
    mym::Clint clint;
    hart.clock = 1234;
    EXPECT_EQ(read(clint, 0xbff8, 8), 123u);
    EXPECT_EQ(read(clint, 0xbffc, 4), 0u);
}

// BEH-DEV-010: a guest may set mtime, which then advances from there.
TEST_F(ClintTest, TimeCanBeSetAndGoesOnAdvancing) {
    mym::Clint clint;
    hart.clock = 1234;
    write(clint, 0xbff8, 5000, 8);
    EXPECT_EQ(read(clint, 0xbff8, 8), 5000u);
    hart.clock = 1300;
    EXPECT_EQ(read(clint, 0xbff8, 8), 5007u);
    write(clint, 0xbffc, 1, 4);
    EXPECT_EQ(read(clint, 0xbff8, 8), (u64{1} << 32) + 5007);

    // The timer deadline follows.
    write(clint, 0xbff8, 100, 8);
    write(clint, 0x4000, 103, 8);
    EXPECT_EQ(hart.pending_interrupts() & mym::interrupt::mti, 0u);
    EXPECT_EQ(hart.next_timer_event(false), 1330u);
    hart.clock = 1330;
    EXPECT_NE(hart.pending_interrupts() & mym::interrupt::mti, 0u);
    write(clint, 0xbff8, 0, 8); // setting time back takes the interrupt away
    EXPECT_EQ(hart.pending_interrupts() & mym::interrupt::mti, 0u);
}

TEST_F(ClintTest, SoftwareInterruptBit) {
    mym::Clint clint;
    write(clint, 0, 0xffff'ffff, 4);
    EXPECT_EQ(read(clint, 0, 4), 1u);
    EXPECT_NE(hart.pending_interrupts() & mym::interrupt::msi, 0u);
    write(clint, 0, 0, 4);
    EXPECT_EQ(hart.pending_interrupts() & mym::interrupt::msi, 0u);
}

TEST_F(ClintTest, TimerInterruptIsPendingFromTheDeadline) {
    mym::Clint clint;
    write(clint, 0x4000, 7, 8);
    hart.clock = 69;
    EXPECT_EQ(hart.pending_interrupts() & mym::interrupt::mti, 0u);
    hart.clock = 70;
    EXPECT_NE(hart.pending_interrupts() & mym::interrupt::mti, 0u);
    write(clint, 0x4000, ~u64{0}, 8);
    EXPECT_EQ(hart.pending_interrupts() & mym::interrupt::mti, 0u) << "a deadline that never comes";
}

TEST_F(ClintTest, RejectsOddAccesses) {
    mym::Clint clint;
    u64 value = 0;
    EXPECT_FALSE(clint.read(hart, 0x4000, 1, value));
    EXPECT_FALSE(clint.read(hart, 0x4002, 4, value));
    EXPECT_FALSE(clint.write(hart, 0xbff8, 2, 0));
    EXPECT_EQ(read(clint, 0x8000, 4), 0u) << "unused registers read as zero";
}

// BEH-DEV-001.
TEST_F(PowerTest, DecodesItsCommands) {
    mym::Power power;
    write(power, 0, 0x1234, 4);
    EXPECT_EQ(power.request(), mym::PowerRequest::none);
    write(power, 4, 0x5555, 4);
    EXPECT_EQ(power.request(), mym::PowerRequest::none) << "only the first register counts";

    write(power, 0, 0x0007'3333, 4);
    EXPECT_EQ(power.request(), mym::PowerRequest::power_off);
    EXPECT_EQ(power.exit_code(), 7u);
    write(power, 0, 0x7777, 4);
    EXPECT_EQ(power.request(), mym::PowerRequest::power_off) << "the first request stands";

    power.reset();
    EXPECT_EQ(power.request(), mym::PowerRequest::none);
    write(power, 0, 0x7777, 4);
    EXPECT_EQ(power.request(), mym::PowerRequest::reset);

    power.reset();
    write(power, 0, 0x0009'5555, 4);
    EXPECT_EQ(power.request(), mym::PowerRequest::power_off);
    EXPECT_EQ(power.exit_code(), 0u) << "the pass command ignores the code";
}

// BEH-MEM-001, BEH-MEM-002, IMP-MEM-003, IMP-MEM-005.
TEST_F(BusTest, DispatchesByAddressAndFaultsElsewhere) {
    mym::Uart uart;
    bus.map(mym::platform::uart_base, mym::platform::uart_size, uart);
    u64 value = 0;
    EXPECT_TRUE(bus.read(hart, mym::platform::uart_base + 5, 1, value));
    EXPECT_EQ(value, 0x60u);
    EXPECT_FALSE(bus.read(hart, mym::platform::uart_base + mym::platform::uart_size, 1, value));
    EXPECT_FALSE(bus.read(hart, 0, 8, value));
    EXPECT_FALSE(bus.write(hart, 0x7fff'ffff, 1, 0)) << "one byte below RAM";
    EXPECT_FALSE(bus.write(hart, 0x7fff'ffff, 2, 0)) << "straddling the start of RAM";

    const u64 ram_end = mym::platform::ram_base + mym::platform::mib;
    EXPECT_TRUE(bus.write(hart, ram_end - 8, 8, 0x0102'0304'0506'0708));
    EXPECT_TRUE(bus.read(hart, ram_end - 4, 4, value));
    EXPECT_EQ(value, 0x0102'0304u);
    EXPECT_FALSE(bus.read(hart, ram_end - 4, 8, value)) << "runs off the end";
    EXPECT_FALSE(bus.read(hart, ~u64{0}, 8, value)) << "wraps around the address space";
    EXPECT_EQ(bus.ram(~u64{0} - 2, 8), nullptr);
}

TEST_F(BusTest, RejectsOverlappingDevices) {
    mym::Uart first;
    mym::Uart second;
    bus.map(0x1000, 0x100, first);
    EXPECT_THROW(bus.map(0x10ff, 0x100, second), mym::Error);
    EXPECT_THROW(bus.map(mym::platform::ram_base, 0x100, second), mym::Error);
    EXPECT_THROW(bus.map(0x2000, 0, second), mym::Error);
    EXPECT_NO_THROW(bus.map(0x1100, 0x100, second));
}

TEST_F(BusTest, ResetZeroesRam) {
    EXPECT_TRUE(bus.write(hart, mym::platform::ram_base + 0x5000, 8, 0x55));
    bus.reset();
    u64 value = 1;
    EXPECT_TRUE(bus.read(hart, mym::platform::ram_base + 0x5000, 8, value));
    EXPECT_EQ(value, 0u);
}

// --- PLIC (BEH-DEV-020) -----------------------------------------------------------

namespace {

constexpr u64 plic_pending = 0x1000;
constexpr u64 plic_enable_m = 0x2000;
constexpr u64 plic_enable_s = 0x2080;
constexpr u64 plic_threshold_m = 0x20'0000;
constexpr u64 plic_claim_m = 0x20'0004;
constexpr u64 plic_threshold_s = 0x20'1000;
constexpr u64 plic_claim_s = 0x20'1004;

constexpr u64 plic_priority(unsigned source) {
    return 4 * u64{source};
}

} // namespace

// BEH-DEV-021: 31 sources, eight priority levels.
TEST_F(PlicTest, RegistersAreWarl) {
    mym::Plic plic(&hart, 1);
    write(plic, plic_priority(10), 0xffff'ffff, 4);
    EXPECT_EQ(read(plic, plic_priority(10), 4), 7u);
    write(plic, plic_priority(0), 5, 4);
    EXPECT_EQ(read(plic, plic_priority(0), 4), 0u) << "there is no source 0";
    write(plic, plic_enable_s, 0xffff'ffff, 4);
    EXPECT_EQ(read(plic, plic_enable_s, 4), 0xffff'fffeu);
    EXPECT_EQ(read(plic, plic_enable_m, 4), 0u) << "each context has its own enables";
    write(plic, plic_threshold_m, 0xff, 4);
    EXPECT_EQ(read(plic, plic_threshold_m, 4), 7u);
    EXPECT_EQ(read(plic, 0x2100, 4), 0u) << "a context that does not exist";

    u64 value = 0;
    EXPECT_FALSE(plic.read(hart, plic_priority(1), 8, value));
    EXPECT_FALSE(plic.read(hart, plic_priority(1) + 1, 1, value));
    EXPECT_FALSE(plic.write(hart, plic_claim_m, 2, 1));
}

TEST_F(PlicTest, RaisesTheLineOfEachContextThatWantsTheSource) {
    mym::Plic plic(&hart, 1);
    write(plic, plic_priority(10), 3, 4);
    write(plic, plic_enable_s, 1u << 10, 4);
    plic.set_level(10, true);
    EXPECT_EQ(read(plic, plic_pending, 4), 1u << 10);
    EXPECT_TRUE(hart.seip.load());
    EXPECT_FALSE(hart.meip.load()) << "the M-mode context has not enabled it";

    write(plic, plic_threshold_s, 3, 4);
    EXPECT_FALSE(hart.seip.load()) << "the priority must exceed the threshold";
    write(plic, plic_threshold_s, 2, 4);
    EXPECT_TRUE(hart.seip.load());
    write(plic, plic_enable_m, 1u << 10, 4);
    EXPECT_TRUE(hart.meip.load());
    plic.set_level(10, false);
    EXPECT_FALSE(hart.seip.load());
    EXPECT_FALSE(hart.meip.load());
    EXPECT_EQ(read(plic, plic_pending, 4), 0u);

    write(plic, plic_priority(10), 0, 4);
    plic.set_level(10, true);
    EXPECT_FALSE(hart.meip.load()) << "priority 0 never interrupts";
}

// BEH-DEV-021: sources are level-triggered.
TEST_F(PlicTest, ClaimAndCompletion) {
    mym::Plic plic(&hart, 1);
    for (const unsigned source : {3u, 7u, 9u}) {
        write(plic, plic_priority(source), source == 7 ? 5 : 2, 4);
        plic.set_level(source, true);
    }
    EXPECT_EQ(read(plic, plic_claim_m, 4), 0u) << "nothing is enabled for the context";
    write(plic, plic_enable_m, (1u << 3) | (1u << 7) | (1u << 9), 4);
    write(plic, plic_threshold_m, 7, 4);
    EXPECT_FALSE(hart.meip.load());
    EXPECT_EQ(read(plic, plic_claim_m, 4), 7u) << "a claim ignores the threshold";
    write(plic, plic_threshold_m, 0, 4);
    EXPECT_EQ(read(plic, plic_pending, 4), (1u << 3) | (1u << 9))
        << "a claimed source is not pending";
    EXPECT_EQ(read(plic, plic_claim_m, 4), 3u) << "the lowest number among equal priorities";
    EXPECT_EQ(read(plic, plic_claim_m, 4), 9u);
    EXPECT_EQ(read(plic, plic_claim_m, 4), 0u);
    EXPECT_FALSE(hart.meip.load());

    // Completing a source whose line is still high makes it pending again.
    write(plic, plic_claim_m, 7, 4);
    EXPECT_TRUE(hart.meip.load());
    EXPECT_EQ(read(plic, plic_claim_m, 4), 7u);
    plic.set_level(7, false);
    write(plic, plic_claim_m, 7, 4);
    EXPECT_FALSE(hart.meip.load());

    // Completion is ignored for a source the context has not enabled.
    write(plic, plic_enable_m, 1u << 3, 4);
    write(plic, plic_claim_m, 9, 4);
    write(plic, plic_enable_m, (1u << 3) | (1u << 9), 4);
    EXPECT_EQ(read(plic, plic_claim_m, 4), 0u) << "9 is still claimed";
    write(plic, plic_claim_m, 9, 4);
    EXPECT_EQ(read(plic, plic_claim_m, 4), 9u);

    plic.reset();
    EXPECT_EQ(read(plic, plic_enable_m, 4), 0u);
    EXPECT_EQ(read(plic, plic_pending, 4), 0u);
}

// BEH-DEV-032: the UART's interrupts, which reach the hart through the PLIC.
TEST_F(PlicTest, CarriesTheUartInterrupt) {
    mym::Plic plic(&hart, 1);
    mym::Uart uart;
    uart.connect(plic, mym::platform::uart_interrupt);
    write(plic, plic_priority(mym::platform::uart_interrupt), 1, 4);
    write(plic, plic_enable_s, 1u << mym::platform::uart_interrupt, 4);

    const u8 byte = 'k';
    uart.supply(&byte, 1);
    EXPECT_FALSE(hart.seip.load()) << "the receive interrupt is not enabled";
    write(uart, 1, 0x01);
    EXPECT_TRUE(hart.seip.load());
    EXPECT_NE(hart.pending_interrupts() & mym::interrupt::sei, 0u);
    EXPECT_EQ(read(plic, plic_claim_s, 4), mym::platform::uart_interrupt);
    EXPECT_EQ(read(uart, 0), 'k');
    write(plic, plic_claim_s, mym::platform::uart_interrupt, 4);
    EXPECT_FALSE(hart.seip.load()) << "reading the byte dropped the line";

    write(uart, 1, 0x02); // the transmitter is always empty
    EXPECT_TRUE(hart.seip.load());
    EXPECT_EQ(read(uart, 2) & 0x0f, 0x02u);
    EXPECT_FALSE(hart.seip.load()) << "reading the cause acknowledges it";
}

// VER-TIER-001: the digest that machine states are compared by is the same
// for the same values and different for others, on every host.
TEST(Digest, DependsOnEveryValueAndItsPlace) {
    const auto of = [](std::initializer_list<u64> values) {
        mym::Digest digest;
        for (const u64 value : values) {
            digest.add(value);
        }
        return digest.value();
    };
    EXPECT_EQ(of({1, 2, 3}), of({1, 2, 3}));
    EXPECT_NE(of({1, 2, 3}), of({3, 2, 1}));
    EXPECT_NE(of({1, 2, 3}), of({1, 2}));
    EXPECT_NE(of({0}), of({}));
    EXPECT_NE(of({0}), of({0, 0}));
    // The same on every host: a value fixed here, not one computed.
    EXPECT_EQ(of({1, 2, 3}), 0x66c224e6ac9118adu);

    // Bytes are taken eight at a time, least significant first, and a last
    // short group is padded with zeroes.
    const u8 bytes[] = {1, 0, 0, 0, 0, 0, 0, 0, 2, 3};
    mym::Digest from_bytes;
    from_bytes.add(bytes, sizeof bytes);
    EXPECT_EQ(from_bytes.value(), of({1, 0x0302}));
}

// IMP-MEM-004, BEH-DET-002: RAM that was never used is not read to digest
// it, and is the same as RAM that holds zeroes.
TEST_F(BusTest, RamDigestCountsOnlyWhatIsNotZero) {
    mym::Bus large(64 * mym::platform::mib);
    const auto digest_of = [](const mym::Bus& ram) {
        mym::Digest digest;
        ram.add_ram_to(digest);
        return digest.value();
    };
    const u64 empty = digest_of(large);
    EXPECT_EQ(empty, mym::Digest().value()) << "nothing to add";

    const u64 middle = mym::platform::ram_base + 33 * mym::platform::mib + 100;
    *large.ram(middle, 1) = 0;
    EXPECT_EQ(digest_of(large), empty);
    *large.ram(middle, 1) = 7;
    const u64 with_byte = digest_of(large);
    EXPECT_NE(with_byte, empty);
    // The same byte somewhere else is another state.
    *large.ram(middle, 1) = 0;
    *large.ram(middle + mym::platform::page_size, 1) = 7;
    EXPECT_NE(digest_of(large), with_byte);
    EXPECT_NE(digest_of(large), empty);
    large.reset();
    EXPECT_EQ(digest_of(large), empty);
}
