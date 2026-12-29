// Device models and the bus, exercised directly.

#include "core/bus.hpp"
#include "core/devices/clint.hpp"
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
    EXPECT_EQ(hart.timer_deadline(), 1330u);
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
