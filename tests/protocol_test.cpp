// The control protocol: its codec, and the session that turns requests into
// C API calls (INT-GEN-001, INT-GEN-002, INT-PROTO-003, INT-PROTO-005, INT-PROTO-010,
// INT-PROTO-011, VER-UNIT-002).
// tests/serve_test.py drives the same code through a real `mym serve`.

#include "guest_code.hpp"
#include "protocol.hpp"
#include "serve.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace rv;
using mymcli::Session;
using mymcli::protocol::Reader;
using mymcli::protocol::Type;
using mymcli::protocol::Writer;

namespace {

namespace protocol = mymcli::protocol;
using Bytes = std::vector<std::uint8_t>;

constexpr std::uint64_t ram_base = 0x8000'0000;

/// Builds a payload from fields: 32-bit and 64-bit integers, then raw bytes.
struct Payload {
    Payload& u32(std::uint32_t value) {
        Writer(bytes).u32(value);
        return *this;
    }
    Payload& u64(std::uint64_t value) {
        Writer(bytes).u64(value);
        return *this;
    }
    Payload& raw(const Bytes& data) {
        bytes.insert(bytes.end(), data.begin(), data.end());
        return *this;
    }
    Bytes bytes;
};

mym_status status_of(const Bytes& reply) {
    EXPECT_GE(reply.size(), 4u) << "every reply begins with a status (INT-PROTO-005)";
    return reply.size() < 4 ? MYM_ERROR_INTERNAL
                            : static_cast<mym_status>(protocol::load<std::uint32_t>(reply.data()));
}

Bytes send(Session& session, Type type, const Payload& payload = {}) {
    return session.handle(static_cast<std::uint16_t>(type), payload.bytes);
}

mym_status status(Session& session, Type type, const Payload& payload = {}) {
    return status_of(send(session, type, payload));
}

Payload hello() {
    return std::move(Payload().u32(protocol::magic).u32(protocol::version));
}

/// A 1 MiB machine with the defaults otherwise.
Payload small_machine() {
    return std::move(Payload().u32(1).u32(100).u64(1).u32(MYM_TIER_AUTO).u32(0));
}

/// A session past its handshake, with a machine.
struct Ready {
    Ready() {
        EXPECT_EQ(status(session, Type::hello, hello()), MYM_OK);
        EXPECT_EQ(status(session, Type::create, small_machine()), MYM_OK);
    }
    Session session;
};

} // namespace

TEST(Protocol, HeaderIsTwelveLittleEndianBytes) {
    const std::uint8_t bytes[protocol::header_size] = {0x10, 0x20, 0x30, 0x40, 0x08, 0x00,
                                                       0x01, 0x00, 0xef, 0xcd, 0xab, 0x89};
    const protocol::Header header = protocol::decode_header(bytes);
    EXPECT_EQ(header.length, 0x4030'2010u);
    EXPECT_EQ(header.type, static_cast<std::uint16_t>(Type::run));
    EXPECT_EQ(header.flags, protocol::flag_reply);
    EXPECT_EQ(header.sequence, 0x89ab'cdefu);
    std::uint8_t encoded[protocol::header_size] = {};
    protocol::encode_header(header, encoded);
    EXPECT_EQ(std::memcmp(encoded, bytes, sizeof(bytes)), 0);
}

// INT-PROTO-007: a field that is not there is a failure, never a read out of
// bounds.
TEST(Protocol, ReaderStopsAtTheEndOfThePayload) {
    const Bytes payload = Payload().u32(7).u64(0x1122'3344'5566'7788).u32(9).bytes;
    Reader reader(payload);
    EXPECT_EQ(reader.u32(), 7u);
    EXPECT_EQ(reader.u64(), 0x1122'3344'5566'7788u);
    EXPECT_FALSE(reader.complete()) << "four bytes are left";
    EXPECT_EQ(reader.u64(), 0u) << "only four bytes are left";
    EXPECT_FALSE(reader.ok());
    EXPECT_EQ(reader.u32(), 0u) << "a failed reader stays failed";
    EXPECT_TRUE(reader.rest().empty());

    Reader exact(payload);
    exact.u32();
    exact.u64();
    EXPECT_EQ(exact.rest().size(), 4u);
    EXPECT_TRUE(exact.complete());
    Reader empty({});
    EXPECT_TRUE(empty.complete());
}

// INT-PROTO-004: nothing is valid before the handshake, and a mismatch is
// refused and ends the conversation.
TEST(Session, StartsWithAHandshake) {
    Session session;
    EXPECT_EQ(status(session, Type::create, small_machine()), MYM_ERROR_INVALID_STATE);
    EXPECT_EQ(status(session, Type::run, Payload().u64(1)), MYM_ERROR_INVALID_STATE);
    EXPECT_FALSE(session.finished());

    const Bytes reply = send(session, Type::hello, hello());
    ASSERT_EQ(status_of(reply), MYM_OK);
    ASSERT_GE(reply.size(), 12u);
    EXPECT_EQ(protocol::load<std::uint32_t>(reply.data() + 4), protocol::magic);
    EXPECT_EQ(protocol::load<std::uint32_t>(reply.data() + 8), protocol::version);
    EXPECT_EQ(std::string(reply.begin() + 12, reply.end()), mym_version());
    EXPECT_FALSE(session.finished());
    EXPECT_EQ(status(session, Type::run, Payload().u64(1)), MYM_ERROR_INVALID_STATE)
        << "there is no machine yet";
    EXPECT_EQ(status(session, Type::request_stop), MYM_ERROR_INVALID_STATE);
}

TEST(Session, RefusesAnotherProtocol) {
    const Payload wrong[] = {
        std::move(Payload().u32(protocol::magic).u32(protocol::version + 1)),
        std::move(Payload().u32(protocol::magic + 1).u32(protocol::version)),
        std::move(Payload().u32(protocol::magic)),
        {},
    };
    for (const Payload& payload : wrong) {
        Session session;
        const Bytes reply = send(session, Type::hello, payload);
        EXPECT_EQ(status_of(reply), MYM_ERROR_UNSUPPORTED);
        ASSERT_GE(reply.size(), 12u);
        EXPECT_EQ(protocol::load<std::uint32_t>(reply.data() + 8), protocol::version)
            << "the refusal says what this side speaks";
        EXPECT_TRUE(session.finished());
    }
}

// INT-PROTO-009, INT-PROTO-012, INT-CFG-002.
TEST(Session, CreatesOneMachine) {
    Session session;
    ASSERT_EQ(status(session, Type::hello, hello()), MYM_OK);
    EXPECT_EQ(status(session, Type::create, Payload().u32(1)), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(
        status(session, Type::create, Payload().u32(1).u32(100).u64(0).u32(MYM_TIER_AUTO).u32(0)),
        MYM_ERROR_INVALID_ARGUMENT)
        << "no RAM";
    if (!mym::has_jit()) { // INT-CFG-003
        EXPECT_EQ(status(session, Type::create,
                         Payload().u32(1).u32(100).u64(1).u32(MYM_TIER_JIT_FORCED).u32(0)),
                  MYM_ERROR_UNSUPPORTED);
    }
    EXPECT_EQ(status(session, Type::create, Payload().u32(1).u32(100).u64(1).u32(~0u).u32(0)),
              MYM_ERROR_INVALID_ARGUMENT)
        << "a tier policy no enumeration can hold";
    EXPECT_EQ(status(session, Type::create, small_machine()), MYM_OK);
    EXPECT_EQ(status(session, Type::create, small_machine()), MYM_ERROR_INVALID_STATE);

    EXPECT_EQ(status(session, Type::destroy, Payload().u32(0)), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_FALSE(session.finished());
    EXPECT_EQ(status(session, Type::destroy), MYM_OK);
    EXPECT_TRUE(session.finished());
    EXPECT_EQ(status(session, Type::reset), MYM_ERROR_INVALID_STATE);
    EXPECT_EQ(status(session, Type::create, small_machine()), MYM_ERROR_INVALID_STATE);
}

// INT-GEN-001, INT-PROTO-010: each request is its C API function, laid out as
// the interface specification tabulates it.
TEST(Session, RunsAGuestAndCarriesItsUart) {
    Ready ready;
    Session& session = ready.session;
    // Echo one byte from the UART with 1 added, then power off with code 5.
    const Bytes program = mymtest::bytes_of({
        lui(t2, 0x10000),
        lbu(a0, t2, 0),
        addi(a0, a0, 1),
        sb(a0, t2, 0),
        lui(t0, 0x100),
        lui(t1, 0x53),
        addi(t1, t1, 0x333),
        sw(t1, t0, 0),
    });
    EXPECT_EQ(status(session, Type::load_raw, Payload().u64(0x1000).raw(program)),
              MYM_ERROR_INVALID_IMAGE);
    EXPECT_EQ(status(session, Type::load_raw, Payload().u32(1)), MYM_ERROR_INVALID_ARGUMENT);
    ASSERT_EQ(status(session, Type::load_raw, Payload().u64(ram_base + 0x100).raw(program)),
              MYM_OK);
    EXPECT_EQ(status(session, Type::load_elf, Payload().raw(program)), MYM_ERROR_INVALID_IMAGE);
    EXPECT_EQ(status(session, Type::load_elf), MYM_ERROR_INVALID_IMAGE);
    ASSERT_EQ(status(session, Type::set_entry, Payload().u64(ram_base + 0x100)), MYM_OK);
    ASSERT_EQ(status(session, Type::uart_write, Payload().raw({'a'})), MYM_OK);
    EXPECT_EQ(status(session, Type::uart_write), MYM_OK) << "no bytes is allowed";

    const Bytes ran = send(session, Type::run, Payload().u64(10));
    ASSERT_EQ(status_of(ran), MYM_OK);
    ASSERT_EQ(ran.size(), 28u);
    EXPECT_EQ(protocol::load<std::uint32_t>(ran.data() + 4), MYM_STOP_POWER_OFF);
    EXPECT_EQ(protocol::load<std::uint32_t>(ran.data() + 8), 0u);
    EXPECT_EQ(protocol::load<std::uint32_t>(ran.data() + 12), 5u) << "the exit code";
    EXPECT_EQ(protocol::load<std::uint64_t>(ran.data() + 20), 0u) << "ticks";

    Bytes output = send(session, Type::uart_read, Payload().u32(16));
    ASSERT_EQ(status_of(output), MYM_OK);
    EXPECT_EQ(Bytes(output.begin() + 4, output.end()), Bytes{'b'});
    output = send(session, Type::uart_read, Payload().u32(16));
    EXPECT_EQ(output.size(), 4u) << "nothing more";
    EXPECT_EQ(status(session, Type::uart_read, Payload().u32(protocol::max_reply_bytes + 1)),
              MYM_ERROR_INVALID_ARGUMENT);

    EXPECT_EQ(status(session, Type::run, Payload().u64(10)), MYM_ERROR_INVALID_STATE);
    EXPECT_EQ(status(session, Type::run, Payload().u32(10)), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(status(session, Type::reset), MYM_OK);
    EXPECT_EQ(status(session, Type::request_stop), MYM_OK);
    const Bytes stopped = send(session, Type::run, Payload().u64(10));
    EXPECT_EQ(protocol::load<std::uint32_t>(stopped.data() + 4), MYM_STOP_REQUESTED);
}

TEST(Session, InspectsAndDebugs) {
    Ready ready;
    Session& session = ready.session;
    ASSERT_EQ(status(session, Type::load_raw,
                     Payload().u64(ram_base).raw(mymtest::bytes_of({li(a0, 7), nop(), spin()}))),
              MYM_OK);

    const auto value_of = [](const Bytes& reply) {
        EXPECT_EQ(reply.size(), 12u);
        return reply.size() == 12 ? protocol::load<std::uint64_t>(reply.data() + 4) : 0;
    };
    ASSERT_EQ(status(session, Type::add_breakpoint, Payload().u32(0).u32(0).u64(ram_base + 8)),
              MYM_OK);
    Bytes ran = send(session, Type::run, Payload().u64(10));
    EXPECT_EQ(protocol::load<std::uint32_t>(ran.data() + 4), MYM_STOP_BREAKPOINT);
    EXPECT_EQ(value_of(send(session, Type::read_register, Payload().u32(0).u32(10))), 7u);
    EXPECT_EQ(value_of(send(session, Type::read_register, Payload().u32(0).u32(MYM_REGISTER_PC))),
              ram_base + 8);
    EXPECT_EQ(status(session, Type::remove_breakpoint, Payload().u32(0).u32(0).u64(ram_base + 8)),
              MYM_OK);
    EXPECT_EQ(status(session, Type::remove_breakpoint, Payload().u32(0).u32(0).u64(ram_base + 8)),
              MYM_ERROR_INVALID_ARGUMENT);

    ASSERT_EQ(status(session, Type::write_register, Payload().u32(0).u32(11).u64(99)), MYM_OK);
    EXPECT_EQ(value_of(send(session, Type::read_register, Payload().u32(0).u32(11))), 99u);
    const Bytes bad_register = send(session, Type::read_register, Payload().u32(0).u32(65));
    EXPECT_EQ(status_of(bad_register), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(value_of(bad_register), 0u);

    ASSERT_EQ(status(session, Type::write_csr, Payload().u32(0).u32(0x340).u64(0x1234)), MYM_OK);
    EXPECT_EQ(value_of(send(session, Type::read_csr, Payload().u32(0).u32(0x340))), 0x1234u);
    EXPECT_EQ(status(session, Type::read_csr, Payload().u32(0).u32(0x181)),
              MYM_ERROR_INVALID_ARGUMENT);

    ASSERT_EQ(status(session, Type::write_memory, Payload().u64(ram_base + 0x40).raw({1, 2, 3})),
              MYM_OK);
    const Bytes memory = send(session, Type::read_memory, Payload().u64(ram_base + 0x3f).u32(5));
    ASSERT_EQ(status_of(memory), MYM_OK);
    EXPECT_EQ(Bytes(memory.begin() + 4, memory.end()), (Bytes{0, 1, 2, 3, 0}));
    const Bytes outside = send(session, Type::read_memory, Payload().u64(0x1000).u32(5));
    EXPECT_EQ(status_of(outside), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(outside.size(), 4u) << "a failure carries no bytes";
    EXPECT_EQ(status(session, Type::write_memory, Payload().u64(0x1000).raw({1})),
              MYM_ERROR_INVALID_ARGUMENT);

    EXPECT_EQ(value_of(send(session, Type::translate,
                            Payload().u32(0).u32(MYM_ACCESS_READ).u64(ram_base + 5))),
              ram_base + 5);
    for (const std::uint32_t access : {3u, 0x101u, 0x8000'0001u, 0xffff'ffffu}) {
        EXPECT_EQ(status(session, Type::translate, Payload().u32(0).u32(access).u64(ram_base)),
                  MYM_ERROR_INVALID_ARGUMENT)
            << access;
    }

    // The trace, and a step.
    ASSERT_EQ(status(session, Type::set_trace, Payload().u32(1)), MYM_OK);
    ran = send(session, Type::step, Payload().u32(0));
    ASSERT_EQ(status_of(ran), MYM_OK);
    EXPECT_EQ(protocol::load<std::uint32_t>(ran.data() + 4), MYM_STOP_BREAKPOINT);
    EXPECT_EQ(status(session, Type::step, Payload().u32(3)), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(status(session, Type::trace_read, Payload().u32(8)), MYM_ERROR_INVALID_ARGUMENT);
    const Bytes trace = send(session, Type::trace_read, Payload().u32(MYM_TRACE_RECORD_MAX));
    ASSERT_EQ(status_of(trace), MYM_OK);
    ASSERT_EQ(trace.size(), 4u + MYM_TRACE_HEADER_SIZE);
    EXPECT_EQ(protocol::load<std::uint64_t>(trace.data() + 4 + 8), ram_base + 8) << "its pc";
    EXPECT_EQ(status(session, Type::set_trace, Payload().u32(0)), MYM_OK);
}

// INT-GEN-001, INT-OP-005: a kernel boot through the protocol.
TEST(Session, BootsAKernel) {
    Ready ready;
    Session& session = ready.session;
    const Bytes kernel = mymtest::greeting_kernel(0x1000);
    EXPECT_EQ(status(session, Type::load_kernel), MYM_ERROR_INVALID_IMAGE);
    EXPECT_EQ(
        status(session, Type::load_kernel, Payload().raw(Bytes(kernel.begin() + 1, kernel.end()))),
        MYM_ERROR_INVALID_IMAGE);
    ASSERT_EQ(status(session, Type::load_kernel, Payload().raw(kernel)), MYM_OK);
    EXPECT_EQ(status(session, Type::set_entry, Payload().u64(ram_base)), MYM_ERROR_INVALID_STATE);

    const Bytes ran = send(session, Type::run, Payload().u64(10));
    ASSERT_EQ(status_of(ran), MYM_OK);
    EXPECT_EQ(protocol::load<std::uint32_t>(ran.data() + 4), std::uint32_t{MYM_STOP_POWER_OFF});
    const Bytes output = send(session, Type::uart_read, Payload().u32(16));
    ASSERT_EQ(status_of(output), MYM_OK);
    EXPECT_EQ(Bytes(output.begin() + 4, output.end()), Bytes{'K'});
}

// INT-GEN-001, INT-OP-004: the initrd and the command line are the rest of
// their payloads. A command line is text, so a NUL in it is malformed.
TEST(Session, TakesAnInitrdAndACommandLine) {
    Ready ready;
    Session& session = ready.session;
    EXPECT_EQ(status(session, Type::load_initrd, Payload().raw({1, 2, 3})), MYM_OK);
    EXPECT_EQ(status(session, Type::load_initrd), MYM_OK) << "an empty one removes it";
    EXPECT_EQ(status(session, Type::load_initrd, Payload().raw(Bytes(std::size_t{2} << 20))),
              MYM_ERROR_INVALID_IMAGE);
    EXPECT_EQ(status(session, Type::set_command_line, Payload().raw({'o', 'k'})), MYM_OK);
    EXPECT_EQ(status(session, Type::set_command_line), MYM_OK);
    EXPECT_EQ(status(session, Type::set_command_line, Payload().raw({'a', 0, 'b'})),
              MYM_ERROR_INVALID_ARGUMENT);

    // The command line reaches the device tree the hart is handed.
    const std::string text = "console=ttyS0 mym.test=1";
    ASSERT_EQ(
        status(session, Type::set_command_line, Payload().raw(Bytes(text.begin(), text.end()))),
        MYM_OK);
    const Bytes handed = send(session, Type::read_register, Payload().u32(0).u32(11));
    ASSERT_EQ(status_of(handed), MYM_OK);
    const std::uint64_t tree = protocol::load<std::uint64_t>(handed.data() + 4);
    const Bytes blob = send(session, Type::read_memory, Payload().u64(tree).u32(4096));
    ASSERT_EQ(status_of(blob), MYM_OK);
    const std::string contents(blob.begin() + 4, blob.end());
    EXPECT_NE(contents.find(text + '\0'), std::string::npos);
}

// INT-GEN-001, INT-PROTO-010, INT-PROTO-011, INT-SNAP-001: a snapshot is
// taken and collected by one machine process and given to another, in
// pieces each way, and the other's machine goes on as the first's would.
TEST(Session, SnapshotsAndRestores) {
    Ready ready;
    Session& session = ready.session;
    const Bytes program = {0x13, 0x04, 0x14, 0x00, 0x6f, 0xf0, 0xdf, 0xff}; // count in s0
    ASSERT_EQ(status(session, Type::load_raw, Payload().u64(ram_base).raw(program)), MYM_OK);
    ASSERT_EQ(status(session, Type::run, Payload().u64(10)), MYM_OK);

    EXPECT_EQ(status(session, Type::snapshot, Payload().u32(0)), MYM_ERROR_INVALID_ARGUMENT);
    Bytes reply = send(session, Type::snapshot);
    ASSERT_EQ(status_of(reply), MYM_OK);
    ASSERT_EQ(reply.size(), 12u);
    const auto size = protocol::load<std::uint64_t>(reply.data() + 4);
    Bytes snapshot;
    for (;;) {
        reply = send(session, Type::snapshot_read, Payload().u32(777));
        ASSERT_EQ(status_of(reply), MYM_OK);
        if (reply.size() == 4) {
            break;
        }
        snapshot.insert(snapshot.end(), reply.begin() + 4, reply.end());
    }
    EXPECT_EQ(snapshot.size(), size);

    Session other;
    const auto piece = [&](std::size_t from, std::size_t to, std::uint32_t last) {
        return std::move(Payload()
                             .u32(MYM_TIER_INTERPRETER_ONLY)
                             .u32(0)
                             .u32(last)
                             .u32(0)
                             .raw(Bytes(snapshot.begin() + static_cast<std::ptrdiff_t>(from),
                                        snapshot.begin() + static_cast<std::ptrdiff_t>(to))));
    };
    EXPECT_EQ(status(other, Type::restore, piece(0, 100, 0)), MYM_ERROR_INVALID_STATE)
        << "before the handshake";
    ASSERT_EQ(status(other, Type::hello, hello()), MYM_OK);
    EXPECT_EQ(status(other, Type::restore, Payload().u32(0).u32(0)), MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(status(other, Type::restore, Payload().u32(0).u32(0).u32(2).u32(0)),
              MYM_ERROR_INVALID_ARGUMENT);
    EXPECT_EQ(status(other, Type::restore, piece(0, 100, 0)), MYM_OK);
    EXPECT_EQ(status(other, Type::run, Payload().u64(1)), MYM_ERROR_INVALID_STATE)
        << "there is no machine until the last piece";
    ASSERT_EQ(status(other, Type::restore, piece(100, snapshot.size(), 1)), MYM_OK);
    EXPECT_EQ(status(other, Type::restore, piece(0, snapshot.size(), 1)), MYM_ERROR_INVALID_STATE)
        << "INT-PROTO-009";
    EXPECT_EQ(status(other, Type::create, small_machine()), MYM_ERROR_INVALID_STATE);

    for (Session* each : {&session, &other}) {
        ASSERT_EQ(status(*each, Type::run, Payload().u64(10)), MYM_OK);
        reply = send(*each, Type::read_register, Payload().u32(0).u32(8));
        ASSERT_EQ(status_of(reply), MYM_OK);
        EXPECT_EQ(protocol::load<std::uint64_t>(reply.data() + 4), 1000u);
    }

    // What is not a snapshot makes no machine, and another may be tried.
    Session third;
    ASSERT_EQ(status(third, Type::hello, hello()), MYM_OK);
    EXPECT_EQ(status(third, Type::restore,
                     Payload().u32(MYM_TIER_AUTO).u32(0).u32(1).u32(0).raw(program)),
              MYM_ERROR_INVALID_SNAPSHOT);
    EXPECT_EQ(status(third, Type::restore, piece(0, snapshot.size(), 1)), MYM_OK);
}

// INT-PROTO-007: an unknown type or a malformed payload is an error reply.
TEST(Session, AnswersEveryMalformedRequestWithAnError) {
    Ready ready;
    Session& session = ready.session;
    const auto beyond =
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(protocol::last_type) + 1);
    for (const std::uint16_t type : {std::uint16_t{0}, beyond, std::uint16_t{0xffff}}) {
        EXPECT_EQ(status_of(session.handle(type, {})), MYM_ERROR_UNSUPPORTED) << type;
    }
    // The requests with a fixed layout refuse a payload one byte short of
    // theirs and one byte too long.
    const std::pair<Type, std::size_t> fixed[] = {
        {Type::set_entry, 8},          {Type::reset, 0},      {Type::run, 8},
        {Type::request_stop, 0},       {Type::uart_read, 4},  {Type::read_register, 8},
        {Type::write_register, 16},    {Type::read_csr, 8},   {Type::write_csr, 16},
        {Type::read_memory, 12},       {Type::translate, 16}, {Type::add_breakpoint, 16},
        {Type::remove_breakpoint, 16}, {Type::step, 4},       {Type::set_trace, 4},
        {Type::trace_read, 4},         {Type::destroy, 0},    {Type::snapshot, 0},
        {Type::snapshot_read, 4},
    };
    for (const auto& [type, size] : fixed) {
        for (const std::size_t wrong : {size - 1, size + 1}) {
            if (wrong > size + 1) {
                continue; // one short of nothing
            }
            const Bytes payload(wrong, 0);
            EXPECT_EQ(status_of(session.handle(static_cast<std::uint16_t>(type), payload)),
                      MYM_ERROR_INVALID_ARGUMENT)
                << "type " << static_cast<int>(type) << " with " << wrong << " bytes";
        }
    }
    EXPECT_FALSE(session.finished());
}

// BEH-SEC-002 for the frontend's side: no sequence of frames crashes the
// session. Run and destroy are left out: a random slice can be very long.
TEST(Session, SurvivesRandomRequests) {
    Ready ready;
    Session& session = ready.session;
    ASSERT_EQ(status(session, Type::load_raw,
                     Payload().u64(ram_base).raw(mymtest::bytes_of({nop(), spin()}))),
              MYM_OK);
    std::mt19937 random(20261230); // NOLINT: a fixed seed, so that a failure repeats
    for (int round = 0; round < 20000; ++round) {
        auto type = static_cast<std::uint16_t>(random() % 28);
        if (type == static_cast<std::uint16_t>(Type::run) ||
            type == static_cast<std::uint16_t>(Type::destroy)) {
            type = static_cast<std::uint16_t>(Type::step);
        }
        Bytes payload(random() % 28);
        for (std::uint8_t& byte : payload) {
            // Mostly small values, so that many requests are well-formed.
            byte = random() % 4 == 0 ? static_cast<std::uint8_t>(random()) : std::uint8_t{0};
        }
        const Bytes reply = session.handle(type, payload);
        ASSERT_GE(reply.size(), 4u);
        ASSERT_LE(protocol::load<std::uint32_t>(reply.data()),
                  static_cast<std::uint32_t>(MYM_ERROR_NOT_MAPPED));
    }
}
