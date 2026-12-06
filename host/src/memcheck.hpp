#pragma once

// Memcheck-like analyses: leaks from the agent's reachability scans joined with allocation stacks, and the agent error log.

#include "symbols.hpp"
#include "wire.hpp"

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace malgrind::host {

// Tracks live allocations, the agent's leak scans and target memory/stack error events across a run.
class LeakTracker {
public:
    using Ms = std::chrono::milliseconds;

    explicit LeakTracker(Symbolizer& symbols);

    void add_allocs(const AllocBatch& batch);
    void add_error(const AgentError& err);
    void add_scan(const LeakScanPart& part);
    void add_scan_meta(const ScanMeta& meta);
    void resymbolize();

    // JSON {"leaks":[{"kind":"definitely"|"indirectly"|"possibly","region":"internal"|"external"|"iram"|"",
    //                 "stack":[...],"count":u64,"bytes":u64,"oldest_ms":u32}],
    //       "scan":null | {"t_ms":u32,"blocks":u32,"reachable_bytes":u32,"lost":u32,"lost_untruncated":u32,
    //                      "scan_us":u32,"untracked":u32,"confirmed":bool},
    //       "errors":[{"t_ms":u32,"code":u8,"kind":"heap_corrupt"|"stack_overflow"|"alloc_failed"|"unknown",
    //                  "arg":u32,"name":"...","stack":[...]}],
    //       "dropped":u64,"live_bytes":u64,"live_allocs":u64}
    // "scan" is the newest complete scan at `at`. A block is listed only when the scan before it found it lost too (a
    // pointer in a register or on its way to memory looks lost for an instant) and its allocation was seen (it has a
    // stack); the others are counted in "lost" and "untracked".
    [[nodiscard]] std::string json(std::optional<std::chrono::milliseconds> at = std::nullopt) const;

private:
    Symbolizer& symbols_;
    struct Scan {
        std::uint16_t seq = 0;
        std::uint32_t t_ms = 0;
        std::uint32_t blocks = 0;
        std::uint32_t reachable_bytes = 0;
        std::vector<malgrind::LeakEntry> lost;
    };
    struct LiveAlloc {
        std::uint32_t size = 0;
        std::uint32_t t_ms = 0;
        std::vector<std::uint32_t> pcs;
    };

    void advance_live_cache_locked() const;

    mutable std::mutex mutex_;
    std::vector<AllocRecord> allocs_;
    std::vector<AgentError> errors_;
    std::vector<Scan> scans_;       // complete scans, by time. ponytail: all kept; they hold only the lost blocks
    std::map<std::uint32_t, ScanMeta> scan_meta_by_seq_;
    std::optional<Scan> pending_;   // the scan whose parts are arriving
    std::uint64_t dropped_ = 0;
    std::uint32_t max_t_ms_ = 0;

    // Incremental live-allocation cache for live (!at) queries.
    mutable std::map<std::uint32_t, LiveAlloc> live_cache_;
    mutable std::uint64_t live_cache_bytes_ = 0;
    mutable std::size_t live_cache_cursor_ = 0;
    mutable bool live_cache_dirty_ = false;
};

} // namespace malgrind::host
