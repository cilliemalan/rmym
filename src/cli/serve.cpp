#include "serve.hpp"

#include "host_stdio.hpp"
#include "protocol.hpp"

#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <thread>

namespace mymcli {

namespace {

using protocol::Reader;
using protocol::Type;
using protocol::Writer;

using Bytes = std::vector<std::uint8_t>;

/// Whether a 32-bit value from the wire can be held by one of mym.h's
/// enumerations, which are all kept 32 bits wide by a 0x7fffffff member.
/// Converting anything larger would be undefined; the library judges the rest.
constexpr bool fits_enum(std::uint32_t value) noexcept {
    return value <= 0x7fff'ffffu;
}

/// The path of a disk file as it comes in a payload: UTF-8, with no NUL in
/// it, and not empty.
bool is_path(std::span<const std::uint8_t> bytes) noexcept {
    return !bytes.empty() && std::memchr(bytes.data(), 0, bytes.size()) == nullptr;
}

/// The disks of a configuration, from paths and flags that outlive it.
std::vector<mym_disk_config> disks_of(const std::vector<std::string>& paths,
                                      const std::vector<std::uint32_t>& flags,
                                      const std::vector<std::uint64_t>& capacities) {
    std::vector<mym_disk_config> disks;
    for (std::size_t index = 0; index < paths.size(); ++index) {
        mym_disk_config disk{};
        disk.path = paths[index].c_str();
        disk.flags = flags[index];
        disk.write_capacity = index < capacities.size() ? capacities[index] : 0;
        disks.push_back(disk);
    }
    return disks;
}

Bytes status_only(mym_status status) {
    Bytes reply;
    Writer(reply).u32(static_cast<std::uint32_t>(status));
    return reply;
}

/// A reply that is a status followed by a value, which is zero on failure.
Bytes status_and_u64(mym_status status, std::uint64_t value) {
    Bytes reply = status_only(status);
    Writer(reply).u64(status == MYM_OK ? value : 0);
    return reply;
}

Bytes run_reply(mym_status status, const mym_run_result& result) {
    Bytes reply = status_only(status);
    Writer writer(reply);
    writer.u32(static_cast<std::uint32_t>(result.reason));
    writer.u32(result.hart);
    writer.u32(result.exit_code);
    writer.u32(0);
    writer.u64(result.ticks);
    return reply;
}

/// A reply that is a status followed by up to `capacity` bytes that `fill`
/// provides.
template <typename Fill>
Bytes status_and_bytes(std::uint32_t capacity, Fill&& fill) {
    if (capacity > protocol::max_reply_bytes) {
        return status_only(MYM_ERROR_INVALID_ARGUMENT);
    }
    Bytes reply(sizeof(std::uint32_t) + capacity);
    std::size_t size = 0;
    const mym_status status = fill(reply.data() + sizeof(std::uint32_t), capacity, size);
    protocol::store(reply.data(), static_cast<std::uint32_t>(status));
    reply.resize(sizeof(std::uint32_t) + (status == MYM_OK ? size : 0));
    return reply;
}

} // namespace

Session::~Session() {
    mym_machine_destroy(machine_);
}

mym_status Session::request_stop() {
    const std::lock_guard lock(machine_mutex_);
    if (machine_ == nullptr) {
        return MYM_ERROR_INVALID_STATE;
    }
    mym_machine_request_stop(machine_);
    return MYM_OK;
}

mym_status Session::create(std::span<const std::uint8_t> payload) {
    Reader reader(payload);
    mym_machine_config config;
    mym_machine_config_init(&config);
    config.hart_count = reader.u32();
    config.instructions_per_tick = reader.u32();
    config.ram_mib = reader.u64();
    const std::uint32_t tier_policy = reader.u32();
    config.jit_threads = reader.u32();
    // The disks: how many, and for each its write capacity, its flags and
    // its path. The count is checked before it is used as one.
    const std::uint32_t disk_count = reader.u32();
    const std::uint32_t zero = reader.u32();
    if (!reader.ok() || disk_count > MYM_MAX_DISKS || zero != 0) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    std::vector<std::string> paths;
    std::vector<std::uint32_t> flags;
    std::vector<std::uint64_t> capacities;
    for (std::uint32_t index = 0; index < disk_count; ++index) {
        capacities.push_back(reader.u64());
        flags.push_back(reader.u32());
        const std::span<const std::uint8_t> path = reader.bytes(reader.u32());
        if (!reader.ok() || !is_path(path)) {
            return MYM_ERROR_INVALID_ARGUMENT;
        }
        paths.emplace_back(path.begin(), path.end());
    }
    if (!reader.complete() || !fits_enum(tier_policy)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    config.tier_policy = static_cast<mym_tier_policy>(tier_policy);
    const std::vector<mym_disk_config> disks = disks_of(paths, flags, capacities);
    config.disks = disks.data();
    config.disk_count = disk_count;
    if (created_) {
        return MYM_ERROR_INVALID_STATE; // INT-PROTO-009
    }
    mym_machine* machine = nullptr;
    const mym_status status = mym_machine_create(&config, &machine);
    if (status == MYM_OK) {
        const std::lock_guard lock(machine_mutex_);
        machine_ = machine;
        created_ = true;
    }
    return status;
}

/// A snapshot arrives in pieces, since one may be larger than a frame; the
/// last piece says so, and the machine is then created from them all.
mym_status Session::restore(std::span<const std::uint8_t> payload) {
    Reader reader(payload);
    mym_machine_config config;
    mym_machine_config_init(&config);
    const std::uint32_t tier_policy = reader.u32();
    config.jit_threads = reader.u32();
    const std::uint32_t last = reader.u32();
    const std::uint32_t zero = reader.u32();
    if (!reader.ok() || !fits_enum(tier_policy) || last > 1 || zero != 0) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    config.tier_policy = static_cast<mym_tier_policy>(tier_policy);
    if (created_) {
        return MYM_ERROR_INVALID_STATE; // INT-PROTO-009
    }
    const std::span<const std::uint8_t> piece = reader.rest();
    restoring_.insert(restoring_.end(), piece.begin(), piece.end());
    if (last == 0) {
        return MYM_OK;
    }
    Bytes snapshot;
    snapshot.swap(restoring_);
    std::vector<std::string> paths;
    std::vector<std::uint32_t> flags;
    paths.swap(restoring_paths_);
    flags.swap(restoring_flags_);
    const std::vector<mym_disk_config> disks = disks_of(paths, flags, {});
    config.disks = disks.data();
    config.disk_count = static_cast<std::uint32_t>(disks.size());
    mym_machine* machine = nullptr;
    const mym_status status =
        mym_machine_restore(&config, snapshot.data(), snapshot.size(), &machine);
    if (status == MYM_OK) {
        const std::lock_guard lock(machine_mutex_);
        machine_ = machine;
        created_ = true;
    }
    return status;
}

/// Names the file of the next disk of the snapshot being restored
/// (INT-SNAP-006), ahead of the piece that is its last.
mym_status Session::restore_disk(std::span<const std::uint8_t> payload) {
    Reader reader(payload);
    const std::uint32_t flags = reader.u32();
    const std::span<const std::uint8_t> path = reader.rest();
    // Whether a disk is read-only is the snapshot's to say.
    if (!reader.ok() || (flags & ~MYM_DISK_COMMIT) != 0 || !is_path(path)) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    if (created_) {
        return MYM_ERROR_INVALID_STATE; // INT-PROTO-009
    }
    if (restoring_paths_.size() >= MYM_MAX_DISKS) {
        return MYM_ERROR_INVALID_ARGUMENT;
    }
    restoring_paths_.emplace_back(path.begin(), path.end());
    restoring_flags_.push_back(flags);
    return MYM_OK;
}

Bytes Session::handle(std::uint16_t type, std::span<const std::uint8_t> payload) {
    Reader reader(payload);
    const auto message = static_cast<Type>(type);

    if (message == Type::hello) {
        // INT-PROTO-004. The reply carries this side's magic and version,
        // and the library's version string, whether or not they match.
        const std::uint32_t their_magic = reader.u32();
        const std::uint32_t their_version = reader.u32();
        const bool acceptable = reader.complete() && their_magic == protocol::magic &&
                                their_version == protocol::version && !greeted_;
        greeted_ = greeted_ || acceptable;
        finished_ = finished_ || !acceptable;
        Bytes reply = status_only(acceptable ? MYM_OK : MYM_ERROR_UNSUPPORTED);
        Writer writer(reply);
        writer.u32(protocol::magic);
        writer.u32(protocol::version);
        const char* const library = mym_version();
        writer.bytes(library, std::strlen(library));
        return reply;
    }
    if (type < static_cast<std::uint16_t>(Type::hello) ||
        type > static_cast<std::uint16_t>(protocol::last_type)) {
        return status_only(MYM_ERROR_UNSUPPORTED);
    }
    if (!greeted_) {
        return status_only(MYM_ERROR_INVALID_STATE);
    }
    if (message == Type::create) {
        return status_only(create(payload));
    }
    if (message == Type::restore) {
        return status_only(restore(payload));
    }
    if (message == Type::restore_disk) {
        return status_only(restore_disk(payload));
    }
    if (message == Type::request_stop) {
        return status_only(reader.complete() ? request_stop() : MYM_ERROR_INVALID_ARGUMENT);
    }
    // Everything else operates on the machine.
    mym_machine* const machine = machine_;
    if (machine == nullptr) {
        return status_only(MYM_ERROR_INVALID_STATE);
    }
    const auto malformed = [] { return status_only(MYM_ERROR_INVALID_ARGUMENT); };

    switch (message) {
    case Type::destroy: {
        if (!reader.complete()) {
            return malformed();
        }
        {
            const std::lock_guard lock(machine_mutex_);
            machine_ = nullptr;
        }
        mym_machine_destroy(machine);
        finished_ = true;
        return status_only(MYM_OK);
    }
    case Type::load_elf: {
        const auto image = reader.rest();
        // An empty image has no address the C API would accept.
        const std::uint8_t none = 0;
        return status_only(
            mym_machine_load_elf(machine, image.empty() ? &none : image.data(), image.size()));
    }
    case Type::load_raw: {
        const std::uint64_t address = reader.u64();
        if (!reader.ok()) {
            return malformed();
        }
        const auto image = reader.rest();
        return status_only(mym_machine_load_raw(machine, address, image.data(), image.size()));
    }
    case Type::set_entry: {
        const std::uint64_t address = reader.u64();
        return reader.complete() ? status_only(mym_machine_set_entry(machine, address))
                                 : malformed();
    }
    case Type::load_kernel: {
        const auto kernel = reader.rest();
        return status_only(mym_machine_load_kernel(machine, kernel.data(), kernel.size()));
    }
    case Type::load_initrd: {
        const auto initrd = reader.rest();
        return status_only(mym_machine_load_initrd(machine, initrd.data(), initrd.size()));
    }
    case Type::set_command_line: {
        // The C API takes a string, which cannot hold the NUL that bytes can.
        const auto bytes = reader.rest();
        const std::string text(bytes.begin(), bytes.end());
        if (text.find('\0') != std::string::npos) {
            return malformed();
        }
        return status_only(mym_machine_set_command_line(machine, text.c_str()));
    }
    case Type::reset:
        return reader.complete() ? status_only(mym_machine_reset(machine)) : malformed();
    case Type::run: {
        const std::uint64_t ticks = reader.u64();
        if (!reader.complete()) {
            return malformed();
        }
        mym_run_result result{};
        const mym_status status = mym_machine_run(machine, ticks, &result);
        return run_reply(status, result);
    }
    case Type::step: {
        const std::uint32_t hart = reader.u32();
        if (!reader.complete()) {
            return malformed();
        }
        mym_run_result result{};
        const mym_status status = mym_machine_step(machine, hart, &result);
        return run_reply(status, result);
    }
    case Type::uart_write: {
        const auto bytes = reader.rest();
        return status_only(mym_machine_uart_write(machine, bytes.data(), bytes.size()));
    }
    case Type::uart_read: {
        const std::uint32_t capacity = reader.u32();
        if (!reader.complete()) {
            return malformed();
        }
        return status_and_bytes(capacity, [&](void* buffer, std::size_t room, std::size_t& size) {
            return mym_machine_uart_read(machine, buffer, room, &size);
        });
    }
    case Type::read_register: {
        const std::uint32_t hart = reader.u32();
        const std::uint32_t number = reader.u32();
        if (!reader.complete()) {
            return malformed();
        }
        std::uint64_t value = 0;
        const mym_status status = mym_machine_read_register(machine, hart, number, &value);
        return status_and_u64(status, value);
    }
    case Type::write_register: {
        const std::uint32_t hart = reader.u32();
        const std::uint32_t number = reader.u32();
        const std::uint64_t value = reader.u64();
        return reader.complete()
                   ? status_only(mym_machine_write_register(machine, hart, number, value))
                   : malformed();
    }
    case Type::read_csr: {
        const std::uint32_t hart = reader.u32();
        const std::uint32_t address = reader.u32();
        if (!reader.complete()) {
            return malformed();
        }
        std::uint64_t value = 0;
        const mym_status status = mym_machine_read_csr(machine, hart, address, &value);
        return status_and_u64(status, value);
    }
    case Type::write_csr: {
        const std::uint32_t hart = reader.u32();
        const std::uint32_t address = reader.u32();
        const std::uint64_t value = reader.u64();
        return reader.complete() ? status_only(mym_machine_write_csr(machine, hart, address, value))
                                 : malformed();
    }
    case Type::read_memory: {
        const std::uint64_t address = reader.u64();
        const std::uint32_t size = reader.u32();
        if (!reader.complete()) {
            return malformed();
        }
        return status_and_bytes(size, [&](void* buffer, std::size_t room, std::size_t& read) {
            read = room;
            return mym_machine_read_memory(machine, address, buffer, room);
        });
    }
    case Type::write_memory: {
        const std::uint64_t address = reader.u64();
        if (!reader.ok()) {
            return malformed();
        }
        const auto bytes = reader.rest();
        return status_only(mym_machine_write_memory(machine, address, bytes.data(), bytes.size()));
    }
    case Type::translate: {
        const std::uint32_t hart = reader.u32();
        const std::uint32_t access = reader.u32();
        const std::uint64_t address = reader.u64();
        if (!reader.complete() || !fits_enum(access)) {
            return malformed();
        }
        std::uint64_t physical = 0;
        const mym_status status = mym_machine_translate(machine, hart, address,
                                                        static_cast<mym_access>(access), &physical);
        return status_and_u64(status, physical);
    }
    case Type::add_breakpoint:
    case Type::remove_breakpoint: {
        const std::uint32_t hart = reader.u32();
        reader.u32(); // padding
        const std::uint64_t address = reader.u64();
        if (!reader.complete()) {
            return malformed();
        }
        return status_only(message == Type::add_breakpoint
                               ? mym_machine_add_breakpoint(machine, hart, address)
                               : mym_machine_remove_breakpoint(machine, hart, address));
    }
    case Type::set_trace: {
        const std::uint32_t enabled = reader.u32();
        return reader.complete() ? status_only(mym_machine_set_trace(machine, enabled != 0 ? 1 : 0))
                                 : malformed();
    }
    case Type::trace_read: {
        const std::uint32_t capacity = reader.u32();
        if (!reader.complete()) {
            return malformed();
        }
        return status_and_bytes(capacity, [&](void* buffer, std::size_t room, std::size_t& size) {
            return mym_machine_trace_read(machine, buffer, room, &size);
        });
    }
    case Type::snapshot: {
        if (!reader.complete()) {
            return malformed();
        }
        std::uint64_t size = 0;
        const mym_status status = mym_machine_snapshot(machine, &size);
        Bytes reply = status_only(status);
        Writer(reply).u64(size);
        return reply;
    }
    case Type::snapshot_read: {
        const std::uint32_t capacity = reader.u32();
        if (!reader.complete()) {
            return malformed();
        }
        return status_and_bytes(capacity, [&](void* buffer, std::size_t room, std::size_t& size) {
            return mym_machine_snapshot_read(machine, buffer, room, &size);
        });
    }
    case Type::disk_commit: {
        const std::uint32_t disk = reader.u32();
        if (!reader.complete()) {
            return malformed();
        }
        return status_only(mym_machine_disk_commit(machine, disk));
    }
    case Type::hello:
    case Type::create:
    case Type::restore:
    case Type::restore_disk:
    case Type::request_stop:
        break; // handled above
    }
    return status_only(MYM_ERROR_UNSUPPORTED);
}

// --- The loop -----------------------------------------------------------------

namespace {

/// A request as the reading thread hands it to the serving thread.
struct Request {
    protocol::Header header;
    Bytes payload;
    /// A reply decided by the reading thread: for a frame that is too long,
    /// and for a stop request, which it has already carried out.
    std::optional<mym_status> settled;
};

/// Requests in the order they arrived. Standard input is read on a thread of
/// its own so that a stop request can take effect while a run is in progress
/// (INT-PROTO-006), and so that the end of input is noticed at once
/// (INT-PROTO-001).
class Inbox {
public:
    void put(Request request) {
        const std::lock_guard lock(mutex_);
        requests_.push_back(std::move(request));
        changed_.notify_one();
    }

    void close() {
        const std::lock_guard lock(mutex_);
        closed_ = true;
        changed_.notify_one();
    }

    /// The next request, or nothing once input has ended. Requests that
    /// arrived before the end of input are dropped with it: nobody is left
    /// to read their replies.
    std::optional<Request> take() {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return closed_ || !requests_.empty(); });
        if (closed_) {
            return std::nullopt;
        }
        Request request = std::move(requests_.front());
        requests_.pop_front();
        return request;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Request> requests_;
    bool closed_ = false;
};

bool read_exactly(std::uint8_t* buffer, std::size_t size) {
    return std::fread(buffer, 1, size, stdin) == size;
}

/// Reads frames from standard input until it ends.
void read_requests(Session& session, Inbox& inbox) {
    for (;;) {
        std::uint8_t raw[protocol::header_size];
        if (!read_exactly(raw, sizeof(raw))) {
            break;
        }
        Request request;
        request.header = protocol::decode_header(raw);
        if (request.header.length > protocol::max_payload) {
            // Refuse it at once, then pass over the payload to stay in step.
            const std::uint32_t length = request.header.length;
            request.settled = MYM_ERROR_INVALID_ARGUMENT;
            inbox.put(std::move(request));
            std::uint8_t discarded[4096];
            std::uint32_t remaining = length;
            while (remaining != 0) {
                const std::size_t step =
                    remaining < sizeof(discarded) ? remaining : sizeof(discarded);
                if (!read_exactly(discarded, step)) {
                    remaining = 0;
                } else {
                    remaining -= static_cast<std::uint32_t>(step);
                }
            }
            if (std::feof(stdin) != 0 || std::ferror(stdin) != 0) {
                break;
            }
            continue;
        }
        request.payload.resize(request.header.length);
        if (!read_exactly(request.payload.data(), request.payload.size())) {
            break;
        }
        const bool is_stop =
            request.header.type == static_cast<std::uint16_t>(Type::request_stop) &&
            request.payload.empty() && (request.header.flags & protocol::flag_reply) == 0;
        if (is_stop) {
            request.settled = session.request_stop();
        }
        inbox.put(std::move(request));
    }
    // The frontend has gone: end whatever is running and let the process exit.
    session.request_stop();
    inbox.close();
}

bool write_reply(const protocol::Header& request, const Bytes& payload) {
    std::uint8_t raw[protocol::header_size];
    protocol::encode_header(protocol::Header{static_cast<std::uint32_t>(payload.size()),
                                             request.type, protocol::flag_reply, request.sequence},
                            raw);
    return std::fwrite(raw, 1, sizeof(raw), stdout) == sizeof(raw) &&
           std::fwrite(payload.data(), 1, payload.size(), stdout) == payload.size() &&
           std::fflush(stdout) == 0;
}

} // namespace

int serve() {
    use_binary_stdio();
    // Neither is destroyed: the reading thread may be blocked in a read when
    // the process leaves, and main exits without running destructors.
    auto* const session = new Session;
    auto* const inbox = new Inbox;
    std::thread([session, inbox] { read_requests(*session, *inbox); }).detach();

    while (!session->finished()) {
        std::optional<Request> request = inbox->take();
        if (!request) {
            break;
        }
        Bytes reply;
        if ((request->header.flags & protocol::flag_reply) != 0) {
            reply = status_only(MYM_ERROR_INVALID_ARGUMENT); // a reply is not a request
        } else if (request->settled) {
            reply = status_only(*request->settled);
        } else {
            reply = session->handle(request->header.type, request->payload);
        }
        if (!write_reply(request->header, reply)) {
            std::fputs("mym: cannot write to standard output\n", stderr);
            return 125;
        }
    }
    return 0;
}

} // namespace mymcli
