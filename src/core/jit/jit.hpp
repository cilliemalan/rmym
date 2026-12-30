#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/hart.hpp"
#include "core/host/executable_memory.hpp"
#include "core/jit/backend.hpp"
#include "core/jit/ir.hpp"

namespace mym::jit {

/// What a JIT is made with.
struct Options {
    /// Compile on the hart's own thread, before the code first runs
    /// (INT-CFG-003), and not on background threads.
    bool forced = false;
    /// Background compilation threads (IMP-JIT-020); 0 derives it from the
    /// host.
    u32 threads = 0;
    /// The size of the code cache in bytes (IMP-JIT-024); 0 is the default.
    std::size_t cache_size = 0;
    /// The size of guest RAM in bytes.
    u64 ram_size = 0;
};

/// Compiled code for one place a hart can be: an address, in a translation
/// context (IMP-JIT-006), with the page that holds it at one place in host
/// memory, which is to say at one physical address.
struct Key {
    u64 pc = 0;
    /// What added to a virtual address in the page gives its host address.
    u64 addend = 0;
    u32 context = 0;

    friend bool operator==(const Key&, const Key&) = default;
};

struct KeyHash {
    std::size_t operator()(const Key& key) const noexcept {
        u64 mixed = (key.pc ^ (key.addend * 0x9e37'79b9'7f4a'7c15u)) + key.context;
        mixed ^= mixed >> 29;
        mixed *= 0xbf58'476d'1ce4'e5b9u;
        return static_cast<std::size_t>(mixed ^ (mixed >> 32));
    }
};

/// The compiled code of a region, where a hart can find it.
struct Entry {
    const u8* code = nullptr;
    /// Which region it is; never 0.
    u32 id = 0;
};

/// The JIT's runtime (IMP-JIT-020 to IMP-JIT-026, IMP-INV-001 to
/// IMP-INV-004): the code cache, what is in it, the threads that compile
/// for it, and the retiring of code whose source a guest writes over.
///
/// A machine has one. Everything but the compiling itself is done on the
/// hart's thread, between visits to compiled code: publishing a region,
/// linking it, and discarding the cache when it is full. Retiring a region
/// can happen while the hart is inside compiled code, on its way through
/// the interpreter's slow path for a store; nothing is taken from under it
/// then, and it leaves at once.
class Jit {
public:
    /// The function that runs compiled code until it leaves.
    using Enter = void (*)(HartState* state, const void* code);

    /// Throws std::bad_alloc if the host gives no executable memory.
    Jit(const Options& options, InterpretFunction interpret, ComputeFunction compute_fp);
    ~Jit();

    Jit(const Jit&) = delete;
    Jit& operator=(const Jit&) = delete;
    Jit(Jit&&) = delete;
    Jit& operator=(Jit&&) = delete;

    bool forced() const noexcept { return options_.forced; }
    Enter enter() const noexcept { return enter_; }

    /// The compiled code for a key, or null.
    const Entry* find(const Key& key) const noexcept {
        const auto found = regions_.find(key);
        return found == regions_.end() ? nullptr : &found->second;
    }

    /// Asks for the region at a key to be compiled, in the background. The
    /// page it is in, at physical address `physical_page` and at
    /// `page_bytes` in host memory, becomes protected against writes: the
    /// caller must then forget that any hart may store to it directly.
    /// Returns whether the page was newly protected.
    bool request(const Key& key, u64 physical_page, const u8* page_bytes);

    /// Compiles the region at a key now, on this thread, and publishes it.
    /// Returns null if there is nothing there to compile. `newly_protected`
    /// is as request() returns.
    const Entry* compile_now(const Key& key, u64 physical_page, const u8* page_bytes,
                             bool& newly_protected);

    /// Whether any region has been compiled in the background and awaits
    /// publish().
    bool has_results() const noexcept { return results_ready_.load(std::memory_order_relaxed); }

    /// Puts regions compiled in the background where harts can find them.
    /// Must not be called while any hart is inside compiled code.
    void publish();

    /// Makes the jump that link `slot` stands for go straight to a region.
    void link(i32 slot, const Entry& entry) noexcept;

    /// Whether stores to the page at a physical address must take the slow
    /// path, because compiled code was made from it (IMP-INV-001).
    bool is_protected(u64 physical) const noexcept {
        const u64 page = (physical - platform::ram_base) >> platform::page_shift;
        return page < pages_in_ram_ && ((protected_[page / 64] >> (page % 64)) & 1) != 0;
    }

    /// To be called before guest memory at [physical, physical + length) is
    /// written, by any means: retires the compiled code made from those
    /// bytes, if there is any (IMP-INV-001, IMP-INV-003).
    void before_write(u64 physical, u64 length) {
        if (length == 0) {
            return;
        }
        const u64 first = (physical - platform::ram_base) >> platform::page_shift;
        const u64 last = (physical + length - 1 - platform::ram_base) >> platform::page_shift;
        for (u64 page = first; page <= last && page < pages_in_ram_; ++page) {
            if (((protected_[page / 64] >> (page % 64)) & 1) != 0) [[unlikely]] {
                written(page, physical, length);
            }
        }
    }

    /// Changes whenever compiled code is retired. A hart that sees it change
    /// forgets what its jump cache holds and leaves compiled code
    /// (IMP-JIT-023).
    u32 retirements() const noexcept { return retirements_.load(std::memory_order_relaxed); }

    /// Discards all compiled code (IMP-JIT-024). Must not be called while
    /// any hart is inside compiled code.
    void discard_all();

    /// How many regions have been published, and how often the cache has
    /// been discarded: for tests.
    u64 published() const noexcept { return published_; }
    u64 discards() const noexcept { return discards_; }

private:
    /// What is known of a page of RAM that compiled code was made from.
    struct Page {
        std::vector<Key> regions;
        /// Which of its bytes regions were made from, a bit for every two.
        std::array<u64, platform::page_size / 2 / 64> coverage{};
        /// Changes when its regions are retired, so that one still being
        /// compiled from what the page held before is not published.
        u32 version = 0;
        /// Regions being compiled from it.
        u32 pending = 0;
        /// How often its regions have been retired.
        u32 retired = 0;
    };

    /// A region to compile.
    struct Job {
        Key key;
        u64 page_index = 0;
        u32 page_version = 0;
        u32 generation = 0;
        std::array<u8, platform::page_size> bytes;
    };

    struct Result {
        Key key;
        u64 page_index = 0;
        u32 page_version = 0;
        u32 generation = 0;
        bool compiled = false;
        Compiled code;
        std::array<u64, platform::page_size / 2 / 64> coverage{};
    };

    std::unique_ptr<Job> make_job(const Key& key, u64 physical_page, const u8* page_bytes,
                                  bool& newly_protected);
    Result compile(const Job& job) const;
    const Entry* place(Result& result);
    void written(u64 page_index, u64 physical, u64 length);
    void retire_page(u64 page_index, Page& page);
    void work();
    void start_threads();

    Options options_;
    Features features_;
    unsigned host_registers_ = 0;
    host::ExecutableMemory cache_;
    std::size_t used_ = 0;
    std::size_t stubs_size_ = 0;
    Enter enter_ = nullptr;
    Runtime runtime_;

    u64 pages_in_ram_ = 0;
    std::vector<u64> protected_;
    std::unordered_map<Key, Entry, KeyHash> regions_;
    std::unordered_map<u64, Page> pages_;
    /// Keys asked for and not yet compiled, and keys with nothing to compile.
    std::unordered_set<Key, KeyHash> waiting_;
    std::unordered_set<Key, KeyHash> hopeless_;
    u32 next_id_ = 1;
    /// Changes when the cache is discarded.
    u32 generation_ = 0;
    std::atomic<u32> retirements_{0};
    u64 published_ = 0;
    u64 discards_ = 0;

    // The links (see Runtime): where each jumps to, where it jumps until it
    // is resolved, and the region it was resolved to.
    u32 link_count_ = 0;
    std::unique_ptr<const void*[]> links_;
    std::unique_ptr<const void*[]> unresolved_;
    struct Free {
        void operator()(void* memory) const noexcept { std::free(memory); }
    };
    std::unique_ptr<u32[], Free> link_target_;
    std::atomic<u32> next_link_{0};

    // The background threads and what passes between them and the hart's.
    std::vector<std::thread> threads_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::unique_ptr<Job>> jobs_;
    std::vector<Result> results_;
    std::atomic<bool> results_ready_{false};
    bool stopping_ = false;
};

} // namespace mym::jit
