#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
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
    /// How many harts run its code. With more than one, what must not happen
    /// under a running hart waits for the machine to bring the harts
    /// together (begin_sync).
    u32 harts = 1;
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
/// A machine has one, which all its harts share. Everything but the
/// compiling itself is done on a hart's thread, between its visits to
/// compiled code: publishing a region, linking it, and discarding the cache
/// when it is full. Retiring a region can happen while harts are inside
/// compiled code, the retiring one on its way through the interpreter's slow
/// path for a store; nothing is taken from under them then, and each leaves
/// at its next check (IMP-JIT-023).
///
/// Its tables are guarded by one lock, so any hart may call anything here at
/// any time (IMP-THR-006). Two things need more than the lock when there are
/// several harts, because they need every hart to have done something first:
///
/// - Before a region is made from a page, no hart may still be storing to
///   the page without its stores being noticed. So the page is first only
///   marked, and compiling from it waits until every hart has given up
///   whatever let it store there directly.
/// - Before the cache is discarded, no hart may be inside compiled code.
///
/// For both the JIT asks for a sync (sync_wanted), which the machine
/// carries out when a hart next returns to it: begin_sync, then the harts
/// brought to where they must be, then finish_sync. With one hart there is
/// nobody to wait for, and both happen at once.
class Jit {
public:
    /// What a hart must do after asking for a region.
    enum class Asked : u8 {
        nothing,
        /// The page the region is in became protected: the hart must forget
        /// that it may store to it directly. Only with one hart.
        newly_protected,
    };

    /// What a hart finds when it looks a key up.
    enum class Found : u8 {
        /// Compiled: here it is.
        code,
        /// Not compiled, and not asked for.
        nothing,
        /// Not compiled, and not to be asked for: it has been already, or
        /// there is nothing there to compile, or the cache is being
        /// discarded.
        unwanted,
    };

    /// Held by whoever writes guest RAM that compiled code may have been
    /// made from, from before_write until the write is done, so that no
    /// region is made from the page meanwhile.
    using WriteLock = std::unique_lock<std::shared_mutex>;

    /// What a sync is to do; see begin_sync.
    struct Sync {
        /// Pages whose stores every hart must have noticed from now on, and
        /// what version of each was marked.
        std::vector<std::pair<u64, u32>> pages;
        bool discard = false;

        bool revoke() const noexcept { return !pages.empty(); }
        explicit operator bool() const noexcept { return discard || !pages.empty(); }
    };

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

    /// Looks for the compiled code of a key, and gives it in `entry` if
    /// there is some. The code stays where it is until the cache is
    /// discarded, whatever becomes of the region.
    Found find(const Key& key, Entry& entry) const;

    /// Asks for the region at a key to be compiled, in the background. The
    /// page it is in, at physical address `physical_page` and at
    /// `page_bytes` in host memory, becomes protected against writes.
    Asked request(const Key& key, u64 physical_page, const u8* page_bytes);

    /// Compiles the region at a key now, on this thread, and publishes it.
    /// Returns nothing if there is nothing there to compile, or if it must
    /// wait for a sync. `asked` is as request() returns.
    std::optional<Entry> compile_now(const Key& key, u64 physical_page, const u8* page_bytes,
                                     Asked& asked);

    /// Whether any region has been compiled in the background and awaits
    /// publish().
    bool has_results() const noexcept { return results_ready_.load(std::memory_order_relaxed); }

    /// Puts regions compiled in the background where harts can find them.
    void publish();

    /// Makes the jump that link `slot` stands for go straight to the region
    /// found for a key, if that is still the region for it.
    void link(i32 slot, const Key& key, const Entry& entry);

    /// Whether stores to the page at a physical address must take the slow
    /// path, because compiled code was made from it (IMP-INV-001).
    bool is_protected(u64 physical) const noexcept {
        const u64 page = (physical - platform::ram_base) >> platform::page_shift;
        return page < pages_in_ram_ && is_protected_page(page);
    }

    /// To be called before guest memory at [physical, physical + length) is
    /// written, by any means: retires the compiled code made from those
    /// bytes, if there is any (IMP-INV-001, IMP-INV-003). If the memory is
    /// of a page compiled code may be made from, `lock` is held from then
    /// on, and the caller keeps it until the write is done. One lock serves
    /// any number of calls.
    void before_write(WriteLock& lock, u64 physical, u64 length) {
        if (length == 0) {
            return;
        }
        const u64 first = (physical - platform::ram_base) >> platform::page_shift;
        const u64 last = (physical + length - 1 - platform::ram_base) >> platform::page_shift;
        for (u64 page = first; page <= last && page < pages_in_ram_; ++page) {
            if (is_protected_page(page)) [[unlikely]] {
                written(lock, page, physical, length);
            }
        }
    }

    /// Changes whenever compiled code is retired. A hart that sees it change
    /// forgets what its jump cache holds and leaves compiled code
    /// (IMP-JIT-023).
    u32 retirements() const noexcept { return retirements_.load(std::memory_order_seq_cst); }

    /// Whether the JIT waits for a sync: the hart that sees it returns to
    /// the machine, which carries the sync out.
    bool sync_wanted() const noexcept { return sync_wanted_.load(std::memory_order_relaxed); }

    /// Says what the sync that is wanted must do, and from then on wants
    /// none. If it is to discard the cache, no hart finds compiled code from
    /// now until finish_sync. The caller then has every hart notice stores
    /// to protected pages, if the sync has pages, and has every hart leave
    /// compiled code and forget what it knows of it, if it discards; and
    /// then calls finish_sync.
    Sync begin_sync();

    /// Completes a sync: regions asked for in its pages are now compiled,
    /// and the cache is discarded if that was wanted.
    void finish_sync(const Sync& sync);

    /// Discards all compiled code (IMP-JIT-024). Must not be called while
    /// any hart is inside compiled code.
    void discard_all();

    /// How many regions have been published, and how often the cache has
    /// been discarded: for tests.
    u64 published() const noexcept { return published_; }
    u64 discards() const noexcept { return discards_; }

private:
    /// A region asked for while its page waits for a sync.
    struct Request {
        Key key;
        const u8* page_bytes = nullptr;
    };

    /// What is known of a page of RAM that compiled code was made from.
    struct Page {
        enum class State : u8 {
            /// Not protected: harts may store to it directly.
            open,
            /// Protected, but some hart may not know it yet: nothing is
            /// compiled from it until a sync has told them all.
            arming,
            /// Protected, and every store to it is noticed.
            armed,
        };
        State state = State::open;
        std::vector<Key> regions;
        /// Regions to compile once it is armed.
        std::vector<Request> requests;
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

    bool is_protected_page(u64 page) const noexcept {
        return ((protected_[page / 64].load(std::memory_order_relaxed) >> (page % 64)) & 1) != 0;
    }
    void set_protected(u64 page, bool on) noexcept;
    Page* prepare(const Key& key, u64 physical_page, Asked& asked);
    std::unique_ptr<Job> make_job(const Key& key, u64 page_index, Page& page, const u8* page_bytes);
    void enqueue(std::unique_ptr<Job> job);
    Result compile(const Job& job) const;
    std::optional<Entry> place(Result& result);
    void cache_full();
    void written(WriteLock& lock, u64 page_index, u64 physical, u64 length);
    void retire_page(u64 page_index, Page& page);
    void discard_locked();
    void work();
    void start_threads();

    Options options_;
    /// Whether one hart is all there is, so that nothing waits for a sync.
    bool alone_ = true;
    /// Whether regions published at one time must start on a host page of
    /// their own, because writing to a page would stop harts running code
    /// from it.
    bool page_per_batch_ = false;
    bool batch_open_ = false;
    Features features_;
    unsigned host_registers_ = 0;
    host::ExecutableMemory cache_;
    std::size_t used_ = 0;
    std::size_t stubs_size_ = 0;
    Enter enter_ = nullptr;
    Runtime runtime_;

    /// Guards everything from here to the threads, except what is atomic.
    mutable std::shared_mutex tables_;
    u64 pages_in_ram_ = 0;
    /// A bit for each page of RAM. Read without the lock.
    std::unique_ptr<std::atomic<u64>[]> protected_;
    std::size_t protected_words_ = 0;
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
    std::atomic<bool> sync_wanted_{false};
    /// Pages that are arming, for the next sync.
    std::vector<u64> arming_;
    /// The cache is full, and waits for a sync to be discarded.
    bool discard_wanted_ = false;
    /// A sync that will discard the cache has begun.
    bool discarding_ = false;

    // The links (see Runtime): where each jumps to, where it jumps until it
    // is resolved, and the region it was resolved to.
    u32 link_count_ = 0;
    /// Compiled code reads these while harts write them, a word at a time
    /// (host::atomic_store).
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
