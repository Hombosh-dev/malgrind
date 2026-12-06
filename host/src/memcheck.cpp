#include "memcheck.hpp"

#include "malgrind/leakscan.hpp"
#include "malgrind/profiler.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <set>
#include <string_view>
#include <utility>

namespace malgrind::host {

namespace {

// Frames of the allocator itself: the hook records the stack from inside malloc, so they sit at the leaf.
bool is_allocator_frame(std::string_view name) noexcept {
    static constexpr std::string_view kPrefixes[] = {
        "heap_caps_", "multi_heap_", "tlsf_", "esp_heap_trace", "__wrap_", "_malloc_r", "_calloc_r", "_realloc_r",
        "_memalign_r", "malloc", "calloc", "realloc", "memalign", "aligned_alloc", "posix_memalign", "pvPort",
        "operator new", "_Znwj", "_Znaj", "_Znwm", "_Znam", "strdup", "strndup", "_strdup_r"};
    return std::ranges::any_of(kPrefixes, [&](std::string_view p) { return name.starts_with(p); });
}

// `stack` is outermost first. Keeps at least one frame.
void trim_allocator_frames(std::vector<std::string>& stack) {
    while (stack.size() > 1 && is_allocator_frame(stack.back())) stack.pop_back();
}

std::string_view leak_kind(std::uint8_t cls) noexcept {
    switch (cls) {
        case kLeakIndirect: return "indirectly";
        case kLeakPossible: return "possibly";
        default: return "definitely";
    }
}

template <class T>
void insert_by_time(std::vector<T>& items, T item) {
    if (items.empty() || item.t_ms >= items.back().t_ms) {
        items.push_back(std::move(item));
        return;
    }
    const auto pos = std::ranges::upper_bound(items, item.t_ms, {}, &T::t_ms);
    items.insert(pos, std::move(item));
}

std::string_view error_kind(std::uint8_t code) noexcept {
    switch (code) {
        case kErrHeapCorrupt: return "heap_corrupt";
        case kErrStackOverflow: return "stack_overflow";
        case kErrAllocFailed: return "alloc_failed";
        default: return "unknown";
    }
}

std::string_view region_name(std::uint8_t region) noexcept {
    switch (region) {
        case kScanRegionInternal: return "internal";
        case kScanRegionExternal: return "external";
        case kScanRegionIram: return "iram";
        default: return "";
    }
}

std::string_view resolve_region(const ScanMeta* meta, std::uint32_t addr) noexcept {
    if (!meta) return "";
    for (const auto& r : meta->ranges) {
        if (addr >= r.begin && addr < r.end) return region_name(r.region);
    }
    return "";
}

} // namespace

LeakTracker::LeakTracker(Symbolizer& symbols) : symbols_(symbols) {}

void LeakTracker::add_allocs(const AllocBatch& batch) {
    for (const auto& rec : batch.records) {
        if (!rec.pcs.empty()) symbols_.prepare(rec.pcs);
    }
    std::scoped_lock lock(mutex_);
    for (const auto& rec : batch.records) {
        max_t_ms_ = std::max(max_t_ms_, rec.t_ms);
        if (!allocs_.empty() && rec.t_ms < allocs_.back().t_ms) {
            live_cache_dirty_ = true;
        }
        insert_by_time(allocs_, rec);
    }
}

void LeakTracker::add_error(const AgentError& err) {
    if (err.code == kErrEventsDropped) {
        std::scoped_lock lock(mutex_);
        dropped_ += err.arg;
        return;
    }
    if (!err.pcs.empty()) symbols_.prepare(err.pcs);
    std::scoped_lock lock(mutex_);
    max_t_ms_ = std::max(max_t_ms_, err.t_ms);
    insert_by_time(errors_, err);
}

void LeakTracker::add_scan(const LeakScanPart& part) {
    std::scoped_lock lock(mutex_);
    max_t_ms_ = std::max(max_t_ms_, part.t_ms);
    if (!pending_ || pending_->seq != part.seq) { // parts of one scan arrive together: a new seq drops a broken scan
        pending_ = Scan{.seq = part.seq, .t_ms = part.t_ms, .blocks = part.blocks,
                        .reachable_bytes = part.reachable_bytes, .lost = {}};
    }
    pending_->lost.insert(pending_->lost.end(), part.entries.begin(), part.entries.end());
    if (!part.last) return;
    if (pending_->lost.size() == part.lost_total) insert_by_time(scans_, std::move(*pending_)); // else a part was lost
    pending_.reset();
}

void LeakTracker::add_scan_meta(const ScanMeta& meta) {
    std::scoped_lock lock(mutex_);
    scan_meta_by_seq_[meta.seq] = meta;
}

void LeakTracker::advance_live_cache_locked() const {
    if (live_cache_dirty_) {
        live_cache_.clear();
        live_cache_bytes_ = 0;
        live_cache_cursor_ = 0;
        live_cache_dirty_ = false;
    }
    for (; live_cache_cursor_ < allocs_.size(); ++live_cache_cursor_) {
        const auto& rec = allocs_[live_cache_cursor_];
        if (rec.op == 0) {
            auto it = live_cache_.find(rec.addr);
            if (it != live_cache_.end()) {
                live_cache_bytes_ -= it->second.size;
                it->second = LiveAlloc{rec.size, rec.t_ms, rec.pcs};
            } else {
                live_cache_.emplace(rec.addr, LiveAlloc{rec.size, rec.t_ms, rec.pcs});
            }
            live_cache_bytes_ += rec.size;
        } else if (rec.op == 1) {
            auto it = live_cache_.find(rec.addr);
            if (it != live_cache_.end()) {
                live_cache_bytes_ -= it->second.size;
                live_cache_.erase(it);
            }
        }
    }
}

void LeakTracker::resymbolize() {
    std::set<std::vector<std::uint32_t>> unique_stacks;
    {
        std::scoped_lock lock(mutex_);
        for (const auto& rec : allocs_) {
            if (!rec.pcs.empty()) unique_stacks.insert(rec.pcs);
        }
        for (const auto& err : errors_) {
            if (!err.pcs.empty()) unique_stacks.insert(err.pcs);
        }
    }
    for (const auto& pcs : unique_stacks) symbols_.prepare(pcs);
}

std::string LeakTracker::json(std::optional<std::chrono::milliseconds> at) const {
    std::scoped_lock lock(mutex_);
    const std::uint64_t end_ms =
        at ? static_cast<std::uint64_t>(std::max<long long>(0, at->count())) : static_cast<std::uint64_t>(max_t_ms_);

    std::map<std::vector<std::uint32_t>, std::vector<std::string>> stack_cache;
    auto stack_for = [&](const std::vector<std::uint32_t>& pcs) -> const std::vector<std::string>& {
        auto [it, inserted] = stack_cache.try_emplace(pcs);
        if (inserted) {
            it->second = symbols_.stack_names(pcs);
            trim_allocator_frames(it->second);
        }
        return it->second;
    };

    std::map<std::uint32_t, LiveAlloc> historical_live;
    const std::map<std::uint32_t, LiveAlloc>* live_ptr = nullptr;
    std::uint64_t live_bytes = 0;

    if (!at) {
        advance_live_cache_locked();
        live_ptr = &live_cache_;
        live_bytes = live_cache_bytes_;
    } else {
        for (const auto& rec : allocs_) {
            if (static_cast<std::uint64_t>(rec.t_ms) > end_ms) break;
            if (rec.op == 0) {
                historical_live[rec.addr] = LiveAlloc{rec.size, rec.t_ms, rec.pcs};
            } else if (rec.op == 1) {
                historical_live.erase(rec.addr);
            }
        }
        for (const auto& [addr, alloc] : historical_live) {
            (void)addr;
            live_bytes += alloc.size;
        }
        live_ptr = &historical_live;
    }
    const auto& live = *live_ptr;

    // The newest scan at `at` and the one before it.
    const auto newer = std::ranges::upper_bound(scans_, static_cast<std::uint32_t>(std::min<std::uint64_t>(end_ms, 0xFFFFFFFFu)), {},
                                                &Scan::t_ms);
    const Scan* scan = newer == scans_.begin() ? nullptr : &*(newer - 1);
    const Scan* before = scan && scan != &scans_.front() ? scan - 1 : nullptr;
    const ScanMeta* meta = nullptr;
    if (scan) {
        if (const auto mit = scan_meta_by_seq_.find(static_cast<std::uint32_t>(scan->seq));
            mit != scan_meta_by_seq_.end()) {
            meta = &mit->second;
        }
    }

    struct Group {
        std::uint64_t count = 0;
        std::uint64_t bytes = 0;
        std::uint32_t oldest_ms = 0;
    };
    std::map<std::tuple<std::uint8_t, std::string, std::vector<std::string>>, Group> groups;
    std::uint32_t untracked = 0;
    if (scan && before) {
        std::set<std::pair<std::uint32_t, std::uint32_t>> lost_before;
        for (const auto& e : before->lost) lost_before.emplace(e.addr, e.size);
        for (const auto& e : scan->lost) {
            if (!lost_before.contains({e.addr, e.size})) continue;
            auto alloc = live.lower_bound(e.addr);
            if (alloc == live.end() || alloc->first >= std::uint64_t{e.addr} + e.size) {
                ++untracked;
                continue;
            }
            // An aligned allocation's pointer is inside the scanned region; a pointer to it is a pointer to its start.
            if (e.cls == kLeakPossible && e.min_ref == alloc->first) continue;
            std::string reg(resolve_region(meta, e.addr));
            auto [it, inserted] = groups.try_emplace({e.cls, std::move(reg), stack_for(alloc->second.pcs)});
            Group& g = it->second;
            if (inserted) g.oldest_ms = alloc->second.t_ms;
            ++g.count;
            g.bytes += e.size;
            g.oldest_ms = std::min(g.oldest_ms, alloc->second.t_ms);
        }
    }

    struct LeakRow {
        std::uint8_t cls = 0;
        std::string region;
        std::vector<std::string> stack;
        Group group;
    };
    std::vector<LeakRow> leak_rows;
    leak_rows.reserve(groups.size());
    for (const auto& [key, group] : groups) {
        leak_rows.push_back({std::get<0>(key), std::get<1>(key), std::get<2>(key), group});
    }
    std::ranges::sort(leak_rows, [](const LeakRow& a, const LeakRow& b) {
        if (a.cls != b.cls) return a.cls < b.cls; // definitely, indirectly, possibly
        if (a.group.bytes != b.group.bytes) return a.group.bytes > b.group.bytes;
        if (a.group.count != b.group.count) return a.group.count > b.group.count;
        if (a.region != b.region) return a.region < b.region;
        return a.stack < b.stack;
    });

    auto leaks = nlohmann::json::array();
    for (const auto& row : leak_rows) {
        leaks.push_back({
            {"kind", leak_kind(row.cls)},
            {"region", row.region},
            {"stack", row.stack},
            {"count", row.group.count},
            {"bytes", row.group.bytes},
            {"oldest_ms", row.group.oldest_ms},
        });
    }
    nlohmann::json scan_json = nullptr;
    if (scan) {
        const std::uint32_t lost_count = static_cast<std::uint32_t>(scan->lost.size());
        const std::uint32_t lost_untruncated = meta ? std::uint32_t{meta->lost_untruncated} : lost_count;
        const std::uint32_t scan_us = meta ? meta->scan_us : 0u;
        scan_json = {
            {"t_ms", scan->t_ms},
            {"blocks", scan->blocks},
            {"reachable_bytes", scan->reachable_bytes},
            {"lost", lost_count},
            {"lost_untruncated", lost_untruncated},
            {"scan_us", scan_us},
            {"untracked", untracked},
            {"confirmed", before != nullptr},
        };
    }

    auto errors = nlohmann::json::array();
    for (const auto& err : errors_) {
        if (static_cast<std::uint64_t>(err.t_ms) > end_ms) break;
        errors.push_back({
            {"t_ms", err.t_ms},
            {"code", err.code},
            {"kind", error_kind(err.code)},
            {"arg", err.arg},
            {"name", err.name},
            {"stack", stack_for(err.pcs)},
        });
    }

    return nlohmann::json{
        {"leaks", std::move(leaks)},
        {"scan", std::move(scan_json)},
        {"errors", std::move(errors)},
        {"dropped", dropped_},
        {"live_bytes", live_bytes},
        {"live_allocs", live.size()},
    }
        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

} // namespace malgrind::host
