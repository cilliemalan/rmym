// Fuzzes the control protocol's request handling (VER-FUZZ-001,
// INT-PROTO-007): the input is a sequence of frames, sent to a session that
// has a machine. No sequence may crash it, and every reply begins with a
// status.
//
// A run request is carried out as a step, since a slice of a length the
// fuzzer chose can take longer than any timeout.
#include "protocol.hpp"
#include "serve.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

namespace {

using mymcli::protocol::Type;

std::vector<std::uint8_t> payload_of(std::initializer_list<std::uint32_t> words) {
    std::vector<std::uint8_t> payload;
    mymcli::protocol::Writer writer(payload);
    for (const std::uint32_t word : words) {
        writer.u32(word);
    }
    return payload;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    mymcli::Session session;
    session.handle(static_cast<std::uint16_t>(Type::hello),
                   payload_of({mymcli::protocol::magic, mymcli::protocol::version}));
    // One hart, 100 instructions to the tick, 1 MiB of RAM, any tier.
    std::vector<std::uint8_t> machine = payload_of({1, 100});
    mymcli::protocol::Writer(machine).u64(1);
    mymcli::protocol::Writer(machine).u32(0);
    mymcli::protocol::Writer(machine).u32(0);
    mymcli::protocol::Writer(machine).u64(0); // no disks
    if (session.handle(static_cast<std::uint16_t>(Type::create), machine) !=
        std::vector<std::uint8_t>{0, 0, 0, 0}) {
        std::abort(); // the fuzzer would be fuzzing a session with no machine
    }

    std::size_t offset = 0;
    while (size - offset >= mymcli::protocol::header_size && !session.finished()) {
        const mymcli::protocol::Header header = mymcli::protocol::decode_header(data + offset);
        offset += mymcli::protocol::header_size;
        const std::size_t length = header.length < size - offset ? header.length : size - offset;
        std::uint16_t type = header.type;
        if (type == static_cast<std::uint16_t>(Type::run)) {
            type = static_cast<std::uint16_t>(Type::step);
        }
        const std::vector<std::uint8_t> reply =
            session.handle(type, std::span<const std::uint8_t>(data + offset, length));
        if (reply.size() < 4) {
            std::abort();
        }
        offset += length;
    }
    return 0;
}
