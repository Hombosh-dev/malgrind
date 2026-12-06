#pragma once

// Memcheck-like analyses: leaks from the agent's reachability scans joined with allocation stacks, and the agent error log.

#include "symbols.hpp"
#include "wire.hpp"

#include <chrono>
#include <cstdint>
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
    void resymbolize();

    // JSON {"leaks":[{"kind":"definitely"|"indirectly"|"possibly","stack":[...],"count":u64,"bytes":u64,"oldest_ms":u32}],
    //       "scan":null | {"t_ms":u32,"blocks":u32,"reachable_bytes":u32,"lost":u32,"untracked":u32,"confirmed":bool},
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

    mutable std::mutex mutex_;
    std::vector<AllocRecord> allocs_;
    std::vector<AgentError> errors_;
    std::vector<Scan> scans_;       // complete scans, by time. ponytail: all kept; they hold only the lost blocks
    std::optional<Scan> pending_;   // the scan whose parts are arriving
    std::uint64_t dropped_ = 0;
    std::uint32_t max_t_ms_ = 0;
};

} // namespace malgrind::host
