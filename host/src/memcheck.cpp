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

} // namespace

LeakTracker::LeakTracker(Symbolizer& symbols) : symbols_(symbols) {}

void LeakTracker::add_allocs(const AllocBatch& batch) {
    for (const auto& rec : batch.records) {
        if (!rec.pcs.empty()) symbols_.prepare(rec.pcs);
    }
    std::scoped_lock lock(mutex_);
    for (const auto& rec : batch.records) {
        max_t_ms_ = std::max(max_t_ms_, rec.t_ms);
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
        pending_ = Scan{.seq = part.seq, .t_ms = part.t_ms, .blocks = part.blocks, .reachable_bytes = part.reachable_bytes};
    }
    pending_->lost.insert(pending_->lost.end(), part.entries.begin(), part.entries.end());
    if (!part.last) return;
    if (pending_->lost.size() == part.lost_total) insert_by_time(scans_, std::move(*pending_)); // else a part was lost
    pending_.reset();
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

    struct LiveAlloc {
        std::uint32_t size = 0;
        std::uint32_t t_ms = 0;
        const std::vector<std::uint32_t>* pcs = nullptr;
    };

    std::map<std::vector<std::uint32_t>, std::vector<std::string>> stack_cache;
    auto stack_for = [&](const std::vector<std::uint32_t>& pcs) -> const std::vector<std::string>& {
        auto [it, inserted] = stack_cache.try_emplace(pcs);
        if (inserted) {
            it->second = symbols_.stack_names(pcs);
            trim_allocator_frames(it->second);
        }
        return it->second;
    };

    std::map<std::uint32_t, LiveAlloc> live;
    for (const auto& rec : allocs_) {
        if (static_cast<std::uint64_t>(rec.t_ms) > end_ms) break;
        if (rec.op == 0) {
            live[rec.addr] = LiveAlloc{rec.size, rec.t_ms, &rec.pcs};
        } else if (rec.op == 1) {
            live.erase(rec.addr);
        }
    }
    std::uint64_t live_bytes = 0;
    for (const auto& [addr, alloc] : live) {
        (void)addr;
        live_bytes += alloc.size;
    }

    // The newest scan at `at` and the one before it.
    const auto newer = std::ranges::upper_bound(scans_, static_cast<std::uint32_t>(std::min<std::uint64_t>(end_ms, 0xFFFFFFFFu)), {},
                                                &Scan::t_ms);
    const Scan* scan = newer == scans_.begin() ? nullptr : &*(newer - 1);
    const Scan* before = scan && scan != &scans_.front() ? scan - 1 : nullptr;

    struct Group {
        std::uint64_t count = 0;
        std::uint64_t bytes = 0;
        std::uint32_t oldest_ms = 0;
    };
    std::map<std::pair<std::uint8_t, std::vector<std::string>>, Group> groups;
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
            auto [it, inserted] = groups.try_emplace({e.cls, stack_for(*alloc->second.pcs)});
            Group& g = it->second;
            if (inserted) g.oldest_ms = alloc->second.t_ms;
            ++g.count;
            g.bytes += e.size;
            g.oldest_ms = std::min(g.oldest_ms, alloc->second.t_ms);
        }
    }

    struct LeakRow {
        std::uint8_t cls = 0;
        std::vector<std::string> stack;
        Group group;
    };
    std::vector<LeakRow> leak_rows;
    leak_rows.reserve(groups.size());
    for (const auto& [key, group] : groups) leak_rows.push_back({key.first, key.second, group});
    std::ranges::sort(leak_rows, [](const LeakRow& a, const LeakRow& b) {
        if (a.cls != b.cls) return a.cls < b.cls; // definitely, indirectly, possibly
        if (a.group.bytes != b.group.bytes) return a.group.bytes > b.group.bytes;
        if (a.group.count != b.group.count) return a.group.count > b.group.count;
        return a.stack < b.stack;
    });

    auto leaks = nlohmann::json::array();
    for (const auto& row : leak_rows) {
        leaks.push_back({
            {"kind", leak_kind(row.cls)},
            {"stack", row.stack},
            {"count", row.group.count},
            {"bytes", row.group.bytes},
            {"oldest_ms", row.group.oldest_ms},
        });
    }
    nlohmann::json scan_json = nullptr;
    if (scan) {
        scan_json = {
            {"t_ms", scan->t_ms},
            {"blocks", scan->blocks},
            {"reachable_bytes", scan->reachable_bytes},
            {"lost", scan->lost.size()},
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
