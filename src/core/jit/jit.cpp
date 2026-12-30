#include "core/jit/jit.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>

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
    : options_(options), features_(backend_features()), host_registers_(backend_host_registers()),
      cache_(options.cache_size != 0 ? options.cache_size : default_cache_size) {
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
    protected_.assign((pages_in_ram_ + 63) / 64, 0);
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

// --- Compiling ----------------------------------------------------------------

std::unique_ptr<Jit::Job> Jit::make_job(const Key& key, u64 physical_page, const u8* page_bytes,
                                        bool& newly_protected) {
    const u64 index = (physical_page - platform::ram_base) >> platform::page_shift;
    newly_protected = false;
    if (index >= pages_in_ram_) {
        return nullptr;
    }
    Page& page = pages_[index];
    if (!options_.forced && page.retired > retirements_tolerated) {
        return nullptr;
    }
    // From here on a write to the page is noticed, so what is read from it
    // now is what the region is of until then.
    u64& word = protected_[index / 64];
    newly_protected = ((word >> (index % 64)) & 1) == 0;
    word |= u64{1} << (index % 64);
    ++page.pending;

    auto job = std::make_unique<Job>();
    job->key = key;
    job->page_index = index;
    job->page_version = page.version;
    job->generation = generation_;
    std::memcpy(job->bytes.data(), page_bytes, job->bytes.size());
    return job;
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

bool Jit::request(const Key& key, u64 physical_page, const u8* page_bytes) {
    if (waiting_.contains(key) || hopeless_.contains(key)) {
        return false;
    }
    bool newly_protected = false;
    std::unique_ptr<Job> job = make_job(key, physical_page, page_bytes, newly_protected);
    if (job == nullptr) {
        return false;
    }
    waiting_.insert(key);
    if (threads_.empty()) {
        start_threads();
    }
    {
        const std::lock_guard lock(mutex_);
        jobs_.push_back(std::move(job));
    }
    wake_.notify_one();
    return newly_protected;
}

const Entry* Jit::compile_now(const Key& key, u64 physical_page, const u8* page_bytes,
                              bool& newly_protected) {
    newly_protected = false;
    if (hopeless_.contains(key)) {
        return nullptr;
    }
    const std::unique_ptr<Job> job = make_job(key, physical_page, page_bytes, newly_protected);
    if (job == nullptr) {
        return nullptr;
    }
    Result result = compile(*job);
    const Entry* entry = place(result);
    if (entry == nullptr && result.compiled) {
        // The cache was full and has been emptied: this region was made for
        // the links it had before, so it is made again.
        bool again = false;
        const std::unique_ptr<Job> second = make_job(key, physical_page, page_bytes, again);
        newly_protected = newly_protected || again;
        if (second != nullptr) {
            result = compile(*second);
            entry = place(result);
        }
    }
    return entry;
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
    std::vector<Result> results;
    {
        const std::lock_guard lock(mutex_);
        results.swap(results_);
        results_ready_.store(false, std::memory_order_relaxed);
    }
    for (Result& result : results) {
        // A result from before the cache was discarded says nothing about
        // what has been asked for since.
        if (result.generation == generation_) {
            waiting_.erase(result.key);
        }
        place(result);
    }
}

/// Puts a compiled region in the cache, if it is still wanted: the cache has
/// not been discarded since it was asked for, and its page has not been
/// written to. Returns where it is, or null.
const Entry* Jit::place(Result& result) {
    if (result.generation != generation_) {
        return nullptr; // its page and its links went with the cache
    }
    Page& page = pages_[result.page_index];
    --page.pending;
    if (result.page_version != page.version) {
        return nullptr;
    }
    if (!result.compiled) {
        // Out of links, which is the cache being full, or nothing there to
        // compile.
        if (next_link_.load(std::memory_order_relaxed) >= link_count_) {
            discard_all();
        } else {
            hopeless_.insert(result.key);
        }
        return nullptr;
    }
    if (const auto existing = regions_.find(result.key); existing != regions_.end()) {
        // Never two regions for one key: links to the first would outlive
        // its retirement.
        return &existing->second;
    }
    const std::vector<u8>& code = result.code.code;
    if (code.size() > cache_.size() - used_) {
        discard_all(); // IMP-JIT-024
        return nullptr;
    }
    const u8* const base = cache_.data() + used_;
    cache_.write(used_, code.data(), code.size());
    used_ += (code.size() + 15) & ~std::size_t{15};
    used_ = std::min(used_, cache_.size());
    for (const Link& link : result.code.links) {
        links_[link.slot] = base + link.unresolved;
        unresolved_[link.slot] = base + link.unresolved;
        link_target_[link.slot] = 0;
    }
    const Entry entry{base, next_id_++};
    const auto placed = regions_.insert_or_assign(result.key, entry).first;
    page.regions.push_back(result.key);
    for (std::size_t index = 0; index < page.coverage.size(); ++index) {
        page.coverage[index] |= result.coverage[index];
    }
    ++published_;
    return &placed->second;
}

void Jit::link(i32 slot, const Entry& entry) noexcept {
    const auto index = static_cast<u32>(slot);
    if (slot < 0 || index >= next_link_.load(std::memory_order_relaxed) || index >= link_count_) {
        return;
    }
    links_[index] = entry.code;
    link_target_[index] = entry.id;
}

// --- Retiring -----------------------------------------------------------------

void Jit::written(u64 page_index, u64 physical, u64 length) {
    const auto found = pages_.find(page_index);
    if (found == pages_.end()) {
        return;
    }
    Page& page = found->second;
    // A region being compiled may be of any of the page's bytes.
    bool affected = page.pending != 0;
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
                links_[slot] = unresolved_[slot];
                link_target_[slot] = 0;
            }
        }
    }
    page.regions.clear();
    page.coverage.fill(0);
    ++page.version; // whatever is being compiled from it is no longer wanted
    protected_[page_index / 64] &= ~(u64{1} << (page_index % 64));
    if (!retired.empty()) {
        // Only if code was really lost: a write that merely beat a
        // compilation to the page costs the harts nothing.
        ++page.retired;
        retirements_.fetch_add(1, std::memory_order_relaxed);
    }
}

void Jit::discard_all() {
    regions_.clear();
    pages_.clear();
    waiting_.clear();
    hopeless_.clear();
    std::fill(protected_.begin(), protected_.end(), u64{0});
    used_ = stubs_size_;
    const u32 links_used = std::min(next_link_.load(std::memory_order_relaxed), link_count_);
    std::fill_n(link_target_.get(), links_used, u32{0});
    next_link_.store(0, std::memory_order_relaxed);
    ++generation_;
    ++discards_;
    retirements_.fetch_add(1, std::memory_order_relaxed);
}

} // namespace mym::jit
