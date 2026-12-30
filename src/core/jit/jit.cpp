#include "core/jit/jit.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>

#include "core/host/atomic.hpp"

namespace mym::jit {

namespace {

constexpr std::size_t default_cache_size = std::size_t{64} << 20;
/// A link for every so many bytes of cache: more than regions use.
constexpr std::size_t cache_bytes_per_link = 128;
/// A page whose compiled code has been retired this often is one the guest
/// keeps writing its code in, and is left to the interpreter.
constexpr u32 retirements_tolerated = 16;

constexpr u32 max_threads = 16;

u32 derived_threads() noexcept {
    const unsigned cores = std::thread::hardware_concurrency();
    return cores > 4 ? 2 : 1;
}

} // namespace

Jit::Jit(const Options& options, InterpretFunction interpret, ComputeFunction compute_fp)
    : options_(options), alone_(options.harts <= 1), features_(backend_features()),
      host_registers_(backend_host_registers()),
      cache_(options.cache_size != 0 ? options.cache_size : default_cache_size) {
    page_per_batch_ = !alone_ && !cache_.writes_beside_running_code();
    Stubs stubs;
    if (!emit_stubs(stubs) || stubs.code.size() > cache_.size()) {
        throw std::bad_alloc();
    }
    cache_.write(0, stubs.code.data(), stubs.code.size());
    // Regions start on a boundary of their own.
    stubs_size_ = (stubs.code.size() + 63) & ~std::size_t{63};
    used_ = stubs_size_;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): calling generated code
    enter_ = reinterpret_cast<Enter>(cache_.data() + stubs.enter);

    link_count_ = static_cast<u32>(cache_.size() / cache_bytes_per_link);
    // Not initialised: a link is written when a region that uses it is
    // published, and none is read before. What it was resolved to is, and
    // starts as nothing.
    links_.reset(new const void*[link_count_]);
    unresolved_.reset(new const void*[link_count_]);
    link_target_.reset(static_cast<u32*>(std::calloc(link_count_, sizeof(u32))));
    if (link_target_ == nullptr) {
        throw std::bad_alloc();
    }

    runtime_.exit_storing_clock = cache_.data() + stubs.exit_storing_clock;
    runtime_.exit = cache_.data() + stubs.exit;
    runtime_.interpret = interpret;
    runtime_.compute_fp = compute_fp;
    runtime_.links = links_.get();
    runtime_.link_count = link_count_;
    runtime_.next_link = &next_link_;

    pages_in_ram_ = options.ram_size >> platform::page_shift;
    protected_words_ = static_cast<std::size_t>((pages_in_ram_ + 63) / 64);
    protected_.reset(new std::atomic<u64>[protected_words_]);
    for (std::size_t word = 0; word < protected_words_; ++word) {
        protected_[word].store(0, std::memory_order_relaxed);
    }
}

Jit::~Jit() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    for (std::thread& thread : threads_) {
        thread.join();
    }
}

void Jit::set_protected(u64 page, bool on) noexcept {
    const u64 bit = u64{1} << (page % 64);
    if (on) {
        protected_[page / 64].fetch_or(bit, std::memory_order_seq_cst);
    } else {
        protected_[page / 64].fetch_and(~bit, std::memory_order_seq_cst);
    }
}

// --- Finding ------------------------------------------------------------------

Jit::Found Jit::find(const Key& key, Entry& entry) const {
    const std::shared_lock lock(tables_);
    if (discarding_) {
        return Found::unwanted;
    }
    if (const auto found = regions_.find(key); found != regions_.end()) {
        entry = found->second;
        return Found::code;
    }
    return waiting_.contains(key) || hopeless_.contains(key) ? Found::unwanted : Found::nothing;
}

// --- Compiling ----------------------------------------------------------------

/// The page a region at a key is to be made from, protected against writes,
/// or null if no region is to be made there now. With the tables locked.
///
/// From the moment a page is protected a store to it is noticed, by every
/// hart that knows. With one hart that is at once, once the caller has
/// revoked what its TLB holds (`asked`). With several the page is armed
/// only by a sync, and until then nothing is read from it.
Jit::Page* Jit::prepare(const Key& key, u64 physical_page, Asked& asked) {
    asked = Asked::nothing;
    const u64 index = (physical_page - platform::ram_base) >> platform::page_shift;
    if (index >= pages_in_ram_ || discarding_ || hopeless_.contains(key)) {
        return nullptr;
    }
    Page& page = pages_[index];
    if (!options_.forced && page.retired > retirements_tolerated) {
        return nullptr;
    }
    if (page.state == Page::State::open) {
        set_protected(index, true);
        if (alone_) {
            page.state = Page::State::armed;
            asked = Asked::newly_protected;
        } else {
            page.state = Page::State::arming;
            arming_.push_back(index);
            sync_wanted_.store(true, std::memory_order_relaxed);
        }
    }
    return &page;
}

/// A job to compile the region at a key from what its page, which is armed,
/// holds now. With the tables locked, which is what keeps the page from
/// being written meanwhile (before_write).
std::unique_ptr<Jit::Job> Jit::make_job(const Key& key, u64 page_index, Page& page,
                                        const u8* page_bytes) {
    ++page.pending;
    auto job = std::make_unique<Job>();
    job->key = key;
    job->page_index = page_index;
    job->page_version = page.version;
    job->generation = generation_;
    std::memcpy(job->bytes.data(), page_bytes, job->bytes.size());
    return job;
}

void Jit::enqueue(std::unique_ptr<Job> job) {
    if (threads_.empty()) {
        start_threads();
    }
    {
        const std::lock_guard lock(mutex_);
        jobs_.push_back(std::move(job));
    }
    wake_.notify_one();
}

Jit::Result Jit::compile(const Job& job) const {
    Result result;
    result.key = job.key;
    result.page_index = job.page_index;
    result.page_version = job.page_version;
    result.generation = job.generation;
    const u64 page = job.key.pc & ~(platform::page_size - 1);
    Region region;
    if (!build_region(job.bytes.data(), page, static_cast<u32>(job.key.pc - page), job.key.context,
                      features_, region)) {
        return result;
    }
    optimize(region);
    allocate_registers(region, host_registers_);
    result.coverage = region.coverage;
    result.compiled = emit_region(region, job.key.pc, job.key.addend, runtime_, result.code);
    return result;
}

Jit::Asked Jit::request(const Key& key, u64 physical_page, const u8* page_bytes) {
    const std::unique_lock lock(tables_);
    if (waiting_.contains(key)) {
        return Asked::nothing;
    }
    Asked asked = Asked::nothing;
    Page* const page = prepare(key, physical_page, asked);
    if (page == nullptr) {
        return asked;
    }
    waiting_.insert(key);
    if (page->state == Page::State::arming) {
        page->requests.push_back(Request{key, page_bytes});
    } else {
        const u64 index = (physical_page - platform::ram_base) >> platform::page_shift;
        enqueue(make_job(key, index, *page, page_bytes));
    }
    return asked;
}

std::optional<Entry> Jit::compile_now(const Key& key, u64 physical_page, const u8* page_bytes,
                                      Asked& asked) {
    asked = Asked::nothing;
    const u64 index = (physical_page - platform::ram_base) >> platform::page_shift;
    // The cache may fill and, with one hart, be emptied there and then: the
    // region was made for the links it had before, so it is made again.
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::unique_ptr<Job> job;
        {
            const std::unique_lock lock(tables_);
            Asked again = Asked::nothing;
            Page* const page = prepare(key, physical_page, again);
            asked = again != Asked::nothing ? again : asked;
            if (page == nullptr || page->state != Page::State::armed) {
                return std::nullopt;
            }
            job = make_job(key, index, *page, page_bytes);
        }
        // Compiled with the tables free for the other harts.
        Result result = compile(*job);
        const std::unique_lock lock(tables_);
        batch_open_ = false;
        const u64 discards_before = discards_;
        if (std::optional<Entry> entry = place(result)) {
            return entry;
        }
        if (!result.compiled || discards_ == discards_before) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

void Jit::start_threads() {
    // More than a few would only wait for one another's work.
    const u32 count =
        std::min(options_.threads != 0 ? options_.threads : derived_threads(), max_threads);
    threads_.reserve(count);
    for (u32 index = 0; index < count; ++index) {
        threads_.emplace_back([this] { work(); });
    }
}

void Jit::work() {
    for (;;) {
        std::unique_ptr<Job> job;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
            if (stopping_) {
                return;
            }
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        Result result;
        try {
            result = compile(*job);
        } catch (...) {
            // No memory to compile with: the region is simply not compiled.
            result = Result{};
            result.key = job->key;
            result.page_index = job->page_index;
            result.page_version = job->page_version;
            result.generation = job->generation;
        }
        {
            const std::lock_guard lock(mutex_);
            results_.push_back(std::move(result));
        }
        results_ready_.store(true, std::memory_order_release);
    }
}

void Jit::publish() {
    const std::unique_lock lock(tables_);
    if (discarding_) {
        return; // what there is to publish stays until the cache is new
    }
    std::vector<Result> results;
    {
        const std::lock_guard results_lock(mutex_);
        results.swap(results_);
        results_ready_.store(false, std::memory_order_relaxed);
    }
    batch_open_ = false;
    for (Result& result : results) {
        // A result from before the cache was discarded says nothing about
        // what has been asked for since.
        if (result.generation == generation_) {
            waiting_.erase(result.key);
        }
        place(result);
    }
}

/// The cache has no room. With one hart it is emptied now; with several
/// that waits for a sync, since harts may be inside it (IMP-JIT-023).
void Jit::cache_full() {
    if (alone_) {
        discard_locked(); // IMP-JIT-024
    } else {
        discard_wanted_ = true;
        sync_wanted_.store(true, std::memory_order_relaxed);
    }
}

/// Puts a compiled region in the cache, if it is still wanted: the cache has
/// not been discarded since it was asked for, and its page has not been
/// written to. Returns where it is, or nothing. With the tables locked.
std::optional<Entry> Jit::place(Result& result) {
    if (result.generation != generation_) {
        return std::nullopt; // its page and its links went with the cache
    }
    Page& page = pages_[result.page_index];
    --page.pending;
    if (result.page_version != page.version) {
        return std::nullopt;
    }
    if (discard_wanted_) {
        return std::nullopt; // made for a cache that is about to go
    }
    if (!result.compiled) {
        // Out of links, which is the cache being full, or nothing there to
        // compile.
        if (next_link_.load(std::memory_order_relaxed) >= link_count_) {
            cache_full();
        } else {
            hopeless_.insert(result.key);
        }
        return std::nullopt;
    }
    if (const auto existing = regions_.find(result.key); existing != regions_.end()) {
        // Never two regions for one key: links to the first would outlive
        // its retirement.
        return existing->second;
    }
    const std::vector<u8>& code = result.code.code;
    if (page_per_batch_ && !batch_open_) {
        // Harts may be running what earlier batches put in this host page.
        const std::size_t host_page = cache_.page_size();
        used_ = std::min((used_ + host_page - 1) / host_page * host_page, cache_.size());
    }
    if (code.size() > cache_.size() - used_) {
        cache_full();
        return std::nullopt;
    }
    batch_open_ = true;
    const u8* const base = cache_.data() + used_;
    cache_.write(used_, code.data(), code.size());
    used_ += (code.size() + 15) & ~std::size_t{15};
    used_ = std::min(used_, cache_.size());
    for (const Link& link : result.code.links) {
        host::atomic_store(&links_[link.slot], base + link.unresolved);
        unresolved_[link.slot] = base + link.unresolved;
        link_target_[link.slot] = 0;
    }
    const Entry entry{base, next_id_++};
    regions_.insert_or_assign(result.key, entry);
    page.regions.push_back(result.key);
    for (std::size_t index = 0; index < page.coverage.size(); ++index) {
        page.coverage[index] |= result.coverage[index];
    }
    ++published_;
    return entry;
}

void Jit::link(i32 slot, const Key& key, const Entry& entry) {
    const std::unique_lock lock(tables_);
    const auto index = static_cast<u32>(slot);
    if (slot < 0 || index >= next_link_.load(std::memory_order_relaxed) || index >= link_count_) {
        return;
    }
    // The region may have been retired since the hart found it: a link to
    // it then would outlive it.
    const auto found = regions_.find(key);
    if (found == regions_.end() || found->second.id != entry.id) {
        return;
    }
    host::atomic_store(&links_[index], entry.code);
    link_target_[index] = entry.id;
}

// --- Syncs --------------------------------------------------------------------

Jit::Sync Jit::begin_sync() {
    const std::unique_lock lock(tables_);
    Sync sync;
    sync_wanted_.store(false, std::memory_order_relaxed);
    if (discard_wanted_ && !discarding_) {
        discarding_ = true;
        sync.discard = true;
        return sync; // the pages go with the cache
    }
    sync.pages.reserve(arming_.size());
    for (const u64 index : arming_) {
        if (const auto found = pages_.find(index);
            found != pages_.end() && found->second.state == Page::State::arming) {
            sync.pages.emplace_back(index, found->second.version);
        }
    }
    arming_.clear();
    return sync;
}

void Jit::finish_sync(const Sync& sync) {
    const std::unique_lock lock(tables_);
    if (sync.discard) {
        discard_locked();
        return;
    }
    for (const auto& [index, version] : sync.pages) {
        const auto found = pages_.find(index);
        // Written to, or discarded, since it was marked: whoever wants a
        // region there asks again.
        if (found == pages_.end() || found->second.state != Page::State::arming ||
            found->second.version != version) {
            continue;
        }
        Page& page = found->second;
        page.state = Page::State::armed;
        std::vector<Request> requests;
        requests.swap(page.requests);
        for (const Request& request : requests) {
            enqueue(make_job(request.key, index, page, request.page_bytes));
        }
    }
}

// --- Retiring -----------------------------------------------------------------

void Jit::written(WriteLock& lock, u64 page_index, u64 physical, u64 length) {
    if (!lock.owns_lock()) {
        lock = WriteLock(tables_);
    }
    const auto found = pages_.find(page_index);
    if (found == pages_.end() || found->second.state == Page::State::open) {
        return;
    }
    Page& page = found->second;
    // A region being compiled, or waiting to be, may be of any of the
    // page's bytes.
    bool affected = page.pending != 0 || page.state == Page::State::arming;
    if (!affected) {
        const u64 page_start = platform::ram_base + (page_index << platform::page_shift);
        const u64 first = std::max(physical, page_start) - page_start;
        const u64 last =
            std::min(physical + length - 1, page_start + platform::page_size - 1) - page_start;
        for (u64 granule = first / 2; granule <= last / 2 && !affected; ++granule) {
            affected = ((page.coverage[granule / 64] >> (granule % 64)) & 1) != 0;
        }
    }
    if (affected) {
        retire_page(page_index, page);
    }
}

/// Retires every region made from a page: nothing leads to them any more,
/// and the page may be stored to directly again. Their code stays where it
/// is until the cache is discarded, since a hart may be in it.
void Jit::retire_page(u64 page_index, Page& page) {
    std::vector<u32> retired;
    retired.reserve(page.regions.size());
    for (const Key& key : page.regions) {
        if (const auto found = regions_.find(key); found != regions_.end()) {
            retired.push_back(found->second.id);
            regions_.erase(found);
        }
    }
    if (!retired.empty()) {
        std::sort(retired.begin(), retired.end());
        const u32 used = std::min(next_link_.load(std::memory_order_relaxed), link_count_);
        for (u32 slot = 0; slot < used; ++slot) {
            if (link_target_[slot] != 0 &&
                std::binary_search(retired.begin(), retired.end(), link_target_[slot])) {
                host::atomic_store(&links_[slot], unresolved_[slot]);
                link_target_[slot] = 0;
            }
        }
    }
    for (const Request& request : page.requests) {
        waiting_.erase(request.key); // never compiled: it may be asked for again
    }
    page.requests.clear();
    page.regions.clear();
    page.coverage.fill(0);
    ++page.version; // whatever is being compiled from it is no longer wanted
    page.state = Page::State::open;
    set_protected(page_index, false);
    if (!retired.empty()) {
        // Only if code was really lost: a write that merely beat a
        // compilation to the page costs the harts nothing.
        ++page.retired;
        retirements_.fetch_add(1, std::memory_order_seq_cst);
    }
}

void Jit::discard_all() {
    const std::unique_lock lock(tables_);
    discard_locked();
}

void Jit::discard_locked() {
    regions_.clear();
    pages_.clear();
    waiting_.clear();
    hopeless_.clear();
    arming_.clear();
    for (std::size_t word = 0; word < protected_words_; ++word) {
        protected_[word].store(0, std::memory_order_seq_cst);
    }
    used_ = stubs_size_;
    batch_open_ = false;
    const u32 links_used = std::min(next_link_.load(std::memory_order_relaxed), link_count_);
    std::fill_n(link_target_.get(), links_used, u32{0});
    next_link_.store(0, std::memory_order_relaxed);
    ++generation_;
    ++discards_;
    discard_wanted_ = false;
    discarding_ = false;
    retirements_.fetch_add(1, std::memory_order_seq_cst);
}

} // namespace mym::jit
