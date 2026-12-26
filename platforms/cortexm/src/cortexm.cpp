#include "malgrind/platform/cortexm.hpp"

#include "malgrind/command.hpp"
#include "malgrind/profiler.hpp"
#ifdef MALGRIND_MEMCHECK
#include "malgrind/events.hpp"
#include "malgrind/leakscan.hpp"
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>

namespace {

constexpr std::uint32_t kFlushMs = 250;
constexpr std::uint32_t kHelloMs = 1000;
constexpr std::uint32_t kHeapMs = 1000;
constexpr std::uint16_t kAgentVersion = 2;
constexpr std::uint16_t kMinRateHz = 10;
constexpr std::uint16_t kMaxRateHz = 5000;
constexpr std::uint16_t kDefaultRateHz = 997;
constexpr std::uint16_t kDefaultTickHz = 1000;
constexpr std::uint8_t kStateSleeping = 0;
constexpr std::uint8_t kStateSampling = 1;

alignas(malgrind::Profiler) std::uint8_t g_profiler_storage[sizeof(malgrind::Profiler)];
malgrind::Profiler* g_profiler = nullptr;
malgrind::CommandParser g_parser;
CortexMConfig g_cfg{};
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_sampling{false};
std::atomic<std::uint32_t> g_analyses{0};
std::atomic<bool> g_in_isr[malgrind::kMaxCores]{};
std::uint16_t g_default_rate_hz = kDefaultRateHz;
std::uint16_t g_tick_hz = kDefaultTickHz;
std::uint32_t g_decim_acc[malgrind::kMaxCores]{};
std::uint16_t g_hello_seq = 0;
std::uint16_t g_heap_seq = 0;
std::uint32_t g_flush_cycles = 0;
std::uint32_t g_sampling_start_ms = 0;
std::uint32_t g_last_flush_ms = 0;
std::uint32_t g_last_hello_ms = 0;
std::uint32_t g_last_heap_ms = 0;
bool g_initial_hello_sent = false;

void wait_sample_isrs() noexcept {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (g_profiler == nullptr) return;
    const std::uint8_t ncores = g_profiler->info().num_cores;
    const std::uint32_t t0_ms = g_cfg.millis != nullptr ? g_cfg.millis(g_cfg.ctx) : 0u;
    constexpr std::uint32_t kMaxSpins = 8192u;
    constexpr std::uint32_t kMaxWaitMs = 2u;
    for (std::uint32_t spin = 0; spin < kMaxSpins; ++spin) {
        bool busy = false;
        for (std::uint8_t c = 0; c < ncores && c < malgrind::kMaxCores; ++c) {
            if (g_in_isr[c].load(std::memory_order_acquire)) {
                busy = true;
                break;
            }
        }
        if (!busy) return;
        if (g_cfg.millis != nullptr &&
            static_cast<std::uint32_t>(g_cfg.millis(g_cfg.ctx) - t0_ms) >= kMaxWaitMs) {
            return;
        }
    }
}

#ifdef MALGRIND_MEMCHECK
#ifndef MALGRIND_MAX_BLOCKS
#define MALGRIND_MAX_BLOCKS 256
#endif

constexpr std::uint32_t kScanMs = 5000;
constexpr std::uint32_t kScanGapMs = 100;
constexpr std::size_t kMaxBlocks = MALGRIND_MAX_BLOCKS;
constexpr std::size_t kBlockTableCap = kMaxBlocks * 2u;
constexpr std::size_t kMcAllocBatch = 16u;
constexpr std::size_t kMcLeakBatch = 16u;
constexpr std::size_t kMcMaxRoots = 16u;
constexpr std::size_t kMcMaxLost = 1024u;
constexpr std::size_t kMcAllocFrameBytes = 12u + 4u + kMcAllocBatch * (14u + 4u * malgrind::kMaxDepth);
constexpr std::size_t kMcTxBytes = kMcAllocFrameBytes > 512u ? kMcAllocFrameBytes : 512u;

static_assert(kMaxBlocks >= 16u && (kMaxBlocks & (kMaxBlocks - 1u)) == 0u,
              "MALGRIND_MAX_BLOCKS must be a power of two >= 16");

struct BlockSlot {
    std::uintptr_t addr = 0;
    std::uint32_t size = 0;
    std::uint32_t ret_pc = 0;
    std::uint8_t state = 0; // 0 = empty, 1 = occupied
};

struct MemcheckState {
    malgrind::EventQueue<64, 8> events;
    BlockSlot table[kBlockTableCap]{};
    std::size_t live_count = 0;
    malgrind::ScanBlock scan_blocks[kMaxBlocks]{};
    std::uint32_t scan_work[kMaxBlocks]{};
    malgrind::AllocEvent flush_allocs[kMcAllocBatch]{};
    malgrind::ErrorEvent flush_errors[8]{};
    malgrind::LeakEntry leak_part[kMcLeakBatch]{};
    std::uint8_t tx_buf[kMcTxBytes]{};

    void clear() noexcept {
        events.clear();
        for (BlockSlot& s : table) s = BlockSlot{};
        live_count = 0;
    }

    static std::size_t hash_addr(std::uintptr_t addr) noexcept {
        return static_cast<std::size_t>(((addr >> 3u) * 2654435761u) & (kBlockTableCap - 1u));
    }

    void track_alloc(std::uintptr_t addr, std::uint32_t size, std::uint32_t ret_pc) noexcept {
        std::size_t idx = hash_addr(addr);
        for (std::size_t probe = 0; probe < kBlockTableCap; ++probe) {
            BlockSlot& s = table[idx];
            if (s.state == 0u) {
                if (live_count >= kMaxBlocks) return;
                s = BlockSlot{addr, size, ret_pc, 1u};
                ++live_count;
                return;
            }
            if (s.addr == addr) {
                s.size = size;
                s.ret_pc = ret_pc;
                return;
            }
            idx = (idx + 1u) & (kBlockTableCap - 1u);
        }
    }

    void track_free(std::uintptr_t addr) noexcept {
        constexpr std::size_t kMask = kBlockTableCap - 1u;
        std::size_t idx = hash_addr(addr);
        for (std::size_t probe = 0; probe < kBlockTableCap; ++probe) {
            if (table[idx].state == 0u) return;
            if (table[idx].addr == addr) {
                if (live_count > 0u) --live_count;
                std::size_t hole = idx;
                std::size_t cur = (hole + 1u) & kMask;
                while (table[cur].state != 0u) {
                    const std::size_t home = hash_addr(table[cur].addr);
                    if (((hole - home) & kMask) < ((cur - home) & kMask)) {
                        table[hole] = table[cur];
                        hole = cur;
                    }
                    cur = (cur + 1u) & kMask;
                }
                table[hole] = BlockSlot{};
                return;
            }
            idx = (idx + 1u) & kMask;
        }
    }
};

MemcheckState g_mc{};
std::uint16_t g_alloc_seq = 0;
std::uint16_t g_error_seq = 0;
std::uint16_t g_scan_seq = 0;
std::uint32_t g_last_scan_ms = 0;
std::atomic<bool> g_scan_pending{false};
bool g_scan_followup_pending = false;
std::uint32_t g_scan_followup_at_ms = 0;

inline std::uint32_t mc_lock() noexcept {
    return g_cfg.lock != nullptr ? g_cfg.lock(g_cfg.ctx) : 0u;
}

inline void mc_unlock(std::uint32_t tok) noexcept {
    if (g_cfg.unlock != nullptr) g_cfg.unlock(g_cfg.ctx, tok);
}

inline std::uint32_t mc_elapsed_ms() noexcept {
    const std::uint32_t now = g_cfg.millis != nullptr ? g_cfg.millis(g_cfg.ctx) : 0u;
    return static_cast<std::uint32_t>(now - g_sampling_start_ms);
}

void sort_scan_blocks(malgrind::ScanBlock* arr, std::size_t n) noexcept {
    // Shellsort (Knuth gaps): freestanding, O(1) stack, fast for <= 1024 blocks.
    std::size_t gap = 1;
    while (gap < n / 3u) gap = gap * 3u + 1u;
    while (gap >= 1u) {
        for (std::size_t i = gap; i < n; ++i) {
            const malgrind::ScanBlock tmp = arr[i];
            std::size_t j = i;
            while (j >= gap && arr[j - gap].addr > tmp.addr) {
                arr[j] = arr[j - gap];
                j -= gap;
            }
            arr[j] = tmp;
        }
        gap /= 3u;
    }
}

void flush_memcheck(std::uint32_t t_ms, std::uint32_t analyses) noexcept {
    if (g_cfg.write_bytes == nullptr) return;
    for (std::size_t b = 0; b < 4u; ++b) {
        const std::uint32_t tok = mc_lock();
        const std::size_t n = g_mc.events.pop_allocs(g_mc.flush_allocs, kMcAllocBatch);
        mc_unlock(tok);
        if (n == 0u) break;
        if ((analyses & malgrind::kCapAllocs) != 0u) {
            const std::size_t bytes =
                malgrind::encode_allocs(g_mc.tx_buf, sizeof(g_mc.tx_buf), g_alloc_seq++, g_mc.flush_allocs, n);
            if (bytes > 0u) g_cfg.write_bytes(g_cfg.ctx, g_mc.tx_buf, bytes);
        }
        if (n < kMcAllocBatch) break;
    }

    std::size_t n_err = 0;
    std::uint32_t dropped = 0;
    {
        const std::uint32_t tok = mc_lock();
        while (n_err < 8u && g_mc.events.pop_error(g_mc.flush_errors[n_err])) ++n_err;
        dropped = g_mc.events.take_dropped();
        mc_unlock(tok);
    }
    if ((analyses & malgrind::kCapErrors) != 0u) {
        for (std::size_t i = 0; i < n_err; ++i) {
            g_mc.flush_errors[i].seq = g_error_seq++;
            const std::size_t bytes = malgrind::encode_error(g_mc.tx_buf, sizeof(g_mc.tx_buf), g_mc.flush_errors[i]);
            if (bytes > 0u) g_cfg.write_bytes(g_cfg.ctx, g_mc.tx_buf, bytes);
        }
    }
    if (dropped > 0u) {
        malgrind::ErrorEvent ev{};
        ev.seq = g_error_seq++;
        ev.t_ms = t_ms;
        ev.code = malgrind::kErrEventsDropped;
        ev.arg = dropped;
        std::memcpy(ev.name, "events", 6);
        const std::size_t bytes = malgrind::encode_error(g_mc.tx_buf, sizeof(g_mc.tx_buf), ev);
        if (bytes > 0u) g_cfg.write_bytes(g_cfg.ctx, g_mc.tx_buf, bytes);
    }
}

void run_cortexm_leak_scan(std::uint32_t t_ms) noexcept {
    if (g_cfg.write_bytes == nullptr || g_cfg.collect_roots == nullptr) return;
    if (g_cfg.in_isr != nullptr && g_cfg.in_isr(g_cfg.ctx)) return;

    const std::uint32_t t0_us = g_cfg.time_us != nullptr ? g_cfg.time_us(g_cfg.ctx) : 0u;

    std::size_t n = 0;
    {
        const std::uint32_t tok = mc_lock();
        for (std::size_t i = 0; i < kBlockTableCap && n < kMaxBlocks; ++i) {
            if (g_mc.table[i].state == 1u) {
                g_mc.scan_blocks[n++] = malgrind::ScanBlock{.addr = g_mc.table[i].addr, .size = g_mc.table[i].size};
            }
        }
        mc_unlock(tok);
    }

    if (n > 1u) sort_scan_blocks(g_mc.scan_blocks, n);

    malgrind::ScanRange raw_roots[kMcMaxRoots]{};
    const std::size_t n_raw = g_cfg.collect_roots(g_cfg.ctx, raw_roots, kMcMaxRoots);
    const std::size_t n_clamped = n_raw <= kMcMaxRoots ? n_raw : kMcMaxRoots;

    // Exclude our own static memcheck storage so nothing in g_mc keeps blocks reachable.
    const std::uintptr_t mc_begin = reinterpret_cast<std::uintptr_t>(&g_mc);
    const std::uintptr_t mc_end = mc_begin + sizeof(g_mc);
    malgrind::ScanRange roots[kMcMaxRoots + 1u]{};
    std::size_t nroots = 0;
    for (std::size_t i = 0; i < n_clamped && nroots < kMcMaxRoots + 1u; ++i) {
        const auto& r = raw_roots[i];
        if (r.end <= r.begin) continue;
        if (mc_end <= r.begin || mc_begin >= r.end) {
            roots[nroots++] = r;
        } else {
            if (mc_begin > r.begin && nroots < kMcMaxRoots + 1u) roots[nroots++] = {r.begin, mc_begin};
            if (mc_end < r.end && nroots < kMcMaxRoots + 1u) roots[nroots++] = {mc_end, r.end};
        }
    }

    malgrind::leak_scan(g_mc.scan_blocks, n, roots, nroots, g_mc.scan_work);

    const std::uint32_t t1_us = g_cfg.time_us != nullptr ? g_cfg.time_us(g_cfg.ctx) : 0u;
    const std::uint32_t scan_us = g_cfg.time_us != nullptr ? static_cast<std::uint32_t>(t1_us - t0_us) : 0u;

    std::uint32_t reachable_bytes = 0;
    std::uint32_t lost = 0;
    std::uint32_t lost_untruncated = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (g_mc.scan_blocks[i].state == malgrind::kLeakReachable) {
            reachable_bytes += static_cast<std::uint32_t>(g_mc.scan_blocks[i].size);
        } else {
            ++lost_untruncated;
            if (lost < kMcMaxLost) ++lost;
        }
    }

    const std::uint16_t seq = g_scan_seq++;
    std::size_t next = 0, sent = 0;
    do {
        std::size_t cnt = 0;
        for (; next < n && cnt < kMcLeakBatch && sent + cnt < lost; ++next) {
            if (g_mc.scan_blocks[next].state == malgrind::kLeakReachable) continue;
            g_mc.leak_part[cnt++] = malgrind::LeakEntry{
                .addr = static_cast<std::uint32_t>(g_mc.scan_blocks[next].addr),
                .size = static_cast<std::uint32_t>(g_mc.scan_blocks[next].size),
                .min_ref = static_cast<std::uint32_t>(g_mc.scan_blocks[next].min_ref),
                .cls = g_mc.scan_blocks[next].state,
            };
        }
        sent += cnt;
        const malgrind::LeakPart part{
            .seq = seq,
            .t_ms = t_ms,
            .last = sent >= lost,
            .blocks = static_cast<std::uint32_t>(n),
            .reachable_bytes = reachable_bytes,
            .lost_total = lost,
        };
        const std::size_t bytes = malgrind::encode_leaks(g_mc.tx_buf, sizeof(g_mc.tx_buf), part, g_mc.leak_part, cnt);
        if (bytes > 0u) g_cfg.write_bytes(g_cfg.ctx, g_mc.tx_buf, bytes);
    } while (sent < lost);

    malgrind::ScanMeta meta{};
    meta.seq = seq;
    meta.scan_us = scan_us;
    meta.lost_untruncated = lost_untruncated > 0xFFFFu ? 0xFFFFu : static_cast<std::uint16_t>(lost_untruncated);
    if (n > 0u) {
        const std::uintptr_t min_a = g_mc.scan_blocks[0].addr;
        const std::uintptr_t last_sz = g_mc.scan_blocks[n - 1u].size ? g_mc.scan_blocks[n - 1u].size : 1u;
        const std::uintptr_t max_a = g_mc.scan_blocks[n - 1u].addr + last_sz;
        meta.regions_mask = static_cast<std::uint8_t>(1u << malgrind::kScanRegionInternal);
        meta.n_ranges = 1u;
        meta.ranges[0] = malgrind::ScanMetaRange{
            .region = malgrind::kScanRegionInternal,
            .begin = static_cast<std::uint32_t>(min_a),
            .end = static_cast<std::uint32_t>(max_a),
        };
    }
    const std::size_t meta_bytes = malgrind::encode_scan_meta(g_mc.tx_buf, sizeof(g_mc.tx_buf), meta);
    if (meta_bytes > 0u) g_cfg.write_bytes(g_cfg.ctx, g_mc.tx_buf, meta_bytes);
}
#endif

constexpr std::uint16_t clamp_rate(std::uint16_t rate_hz) noexcept {
    if (rate_hz < kMinRateHz) return kMinRateHz;
    if (rate_hz > kMaxRateHz) return kMaxRateHz;
    return rate_hz;
}

inline std::uint32_t supported_caps() noexcept {
    std::uint32_t caps = malgrind::kCapSamples;
    if (g_cfg.heap_stats != nullptr) {
        caps |= malgrind::kCapHeap;
    }
#ifdef MALGRIND_MEMCHECK
    caps |= malgrind::kCapAllocs | malgrind::kCapErrors;
#endif
    return caps;
}

inline void reset_decimators() noexcept {
    const std::uint32_t seed = g_tick_hz > 0u ? static_cast<std::uint32_t>(g_tick_hz - 1u) : 0u;
    for (unsigned c = 0; c < malgrind::kMaxCores; ++c) {
        g_decim_acc[c] = seed;
    }
}

inline std::uint32_t read_cycles() noexcept {
    if (g_cfg.cycle_counter != nullptr) {
        return g_cfg.cycle_counter(g_cfg.ctx);
    }
#if (defined(__arm__) || defined(__thumb__)) && !defined(__ARM_ARCH_6M__) && !defined(__ARM_ARCH_8M_BASE__)
    if (g_cfg.has_dwt_cyccnt) {
        return *reinterpret_cast<const volatile std::uint32_t*>(0xE0001004u);
    }
#endif
    return 0u;
}

inline std::uint32_t raw_delta_to_cycles(std::uint32_t delta) noexcept {
    if (g_cfg.has_dwt_cyccnt) {
        return delta;
    }
    // Scale 1 us timer delta to CPU cycles in 64-bit arithmetic to avoid overflow.
    const std::uint64_t scaled =
        (static_cast<std::uint64_t>(delta) * static_cast<std::uint64_t>(g_cfg.cpu_hz)) / 1'000'000ULL;
    return scaled > 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<std::uint32_t>(scaled);
}

void send_hello(bool sampling) noexcept {
    if (g_profiler == nullptr || g_cfg.write_bytes == nullptr) return;
    const malgrind::TargetInfo& info = g_profiler->info();
    const std::uint32_t caps = supported_caps();
    std::uint8_t buf[64]{};
    const malgrind::HelloPayload hello{
        .seq = g_hello_seq++,
        .arch = info.arch,
        .ncores = info.num_cores,
        .cpu_hz = info.cpu_hz,
        .agent_ver = kAgentVersion,
        .caps = caps,
        .state = static_cast<std::uint8_t>(sampling ? kStateSampling : kStateSleeping),
        .rate_hz = g_profiler->rate_hz(),
        .analyses = sampling ? g_analyses.load(std::memory_order_acquire) : 0u,
    };
    const std::size_t n = malgrind::encode_hello(buf, sizeof(buf), hello);
    if (n > 0u) g_cfg.write_bytes(g_cfg.ctx, buf, n);
    g_initial_hello_sent = true;
}

void send_heap(std::uint32_t now_ms) noexcept {
    if (g_cfg.heap_stats == nullptr || g_cfg.write_bytes == nullptr) return;
    malgrind::HeapRegion regions[4]{};
    const std::size_t n = g_cfg.heap_stats(g_cfg.ctx, regions, 4u);
    if (n == 0u) return;
    const std::size_t clamped = n <= 4u ? n : 4u;
    std::uint8_t buf[128]{};
    const std::uint32_t rel_ms = static_cast<std::uint32_t>(now_ms - g_sampling_start_ms);
    const std::size_t len = malgrind::encode_heap(buf, sizeof(buf), g_heap_seq++, rel_ms, regions, clamped);
    if (len > 0u) g_cfg.write_bytes(g_cfg.ctx, buf, len);
}

void flush_samples() noexcept {
    const std::uint32_t start = read_cycles();
    std::uint32_t waiting_raw = 0; // UART/transport blocking time is excluded from CPU flush cost.
    g_profiler->flush(
        [&](const std::uint8_t* d, std::size_t n) noexcept {
            const std::uint32_t tw = read_cycles();
            g_cfg.write_bytes(g_cfg.ctx, d, n);
            waiting_raw += static_cast<std::uint32_t>(read_cycles() - tw);
        },
        []() noexcept {
            if (g_cfg.settle != nullptr) {
                g_cfg.settle(g_cfg.ctx);
            } else {
                wait_sample_isrs();
            }
        },
        g_flush_cycles);
    const std::uint32_t total_raw = static_cast<std::uint32_t>(read_cycles() - start);
    const std::uint32_t cpu_raw =
        total_raw >= waiting_raw ? static_cast<std::uint32_t>(total_raw - waiting_raw) : 0u;
    g_flush_cycles = raw_delta_to_cycles(cpu_raw);
}

void handle_command(const malgrind::Command& cmd) noexcept {
    switch (cmd.cmd) {
        case malgrind::kCmdStart: {
            const std::uint16_t rate = clamp_rate(cmd.rate_hz != 0u ? cmd.rate_hz : g_default_rate_hz);
            const std::uint32_t caps = supported_caps();
            const std::uint32_t analyses = cmd.analyses != 0u ? (cmd.analyses & caps) : caps;
            g_sampling.store(false, std::memory_order_release);
            wait_sample_isrs();
            g_profiler->clear();
            g_profiler->set_rate(rate);
            reset_decimators();
            g_analyses.store(analyses, std::memory_order_release);
            g_flush_cycles = 0;
            if (g_cfg.on_state_change != nullptr) {
                g_cfg.on_state_change(g_cfg.ctx, true, rate);
            }
            const std::uint32_t now_ms = g_cfg.millis(g_cfg.ctx);
            g_sampling_start_ms = now_ms;
            g_last_flush_ms = now_ms;
            g_last_heap_ms = now_ms;
#ifdef MALGRIND_MEMCHECK
            {
                const std::uint32_t tok = mc_lock();
                g_mc.events.clear();
                mc_unlock(tok);
            }
            g_last_scan_ms = now_ms;
            g_scan_pending.store(false, std::memory_order_release);
            g_scan_followup_pending = false;
#endif
            g_sampling.store(true, std::memory_order_release);
            send_hello(true);
            break;
        }
        case malgrind::kCmdStop: {
            g_sampling.store(false, std::memory_order_release);
            g_analyses.store(0u, std::memory_order_release);
            wait_sample_isrs();
            g_profiler->clear();
#ifdef MALGRIND_MEMCHECK
            {
                const std::uint32_t tok = mc_lock();
                g_mc.events.clear();
                mc_unlock(tok);
            }
            g_scan_pending.store(false, std::memory_order_release);
            g_scan_followup_pending = false;
#endif
            g_flush_cycles = 0;
            if (g_cfg.on_state_change != nullptr) {
                g_cfg.on_state_change(g_cfg.ctx, false, g_profiler->rate_hz());
            }
            g_last_hello_ms = g_cfg.millis(g_cfg.ctx);
            send_hello(false);
            break;
        }
        case malgrind::kCmdHello: {
            g_last_hello_ms = g_cfg.millis(g_cfg.ctx);
            send_hello(g_sampling.load(std::memory_order_acquire));
            break;
        }
        case malgrind::kCmdScan: {
#ifdef MALGRIND_MEMCHECK
            g_scan_pending.store(true, std::memory_order_release);
#endif
            if (g_cfg.on_scan != nullptr) {
                g_cfg.on_scan(g_cfg.ctx);
            }
            break;
        }
        default:
            break;
    }
}

} // namespace

extern "C" bool malgrind_cortexm_init(const CortexMConfig& cfg) noexcept {
    if (cfg.write_bytes == nullptr || cfg.millis == nullptr) return false;
    if (cfg.num_cores == 0u || cfg.num_cores > malgrind::kMaxCores) return false;

    g_initialized.store(false, std::memory_order_release);
    g_sampling.store(false, std::memory_order_release);
    wait_sample_isrs();

#if (defined(__arm__) || defined(__thumb__)) && !defined(__ARM_ARCH_6M__) && !defined(__ARM_ARCH_8M_BASE__)
    if (cfg.has_dwt_cyccnt) {
        // Enable CoreDebug DEMCR.TRCENA (bit 24) before writing DWT registers.
        volatile std::uint32_t& demcr = *reinterpret_cast<volatile std::uint32_t*>(0xE000EDFCu);
        demcr |= (1u << 24u);
        // Cortex-M7 (CPUID PartNo 0xC27) locks DWT writes until LAR is unlocked.
        const std::uint32_t cpuid = *reinterpret_cast<const volatile std::uint32_t*>(0xE000ED00u);
        if (((cpuid >> 4u) & 0xFFFu) == 0xC27u) {
            *reinterpret_cast<volatile std::uint32_t*>(0xE0001FB0u) = 0xC5ACCE55u;
        }
        *reinterpret_cast<volatile std::uint32_t*>(0xE0001004u) = 0u;
        volatile std::uint32_t& dwt_ctrl = *reinterpret_cast<volatile std::uint32_t*>(0xE0001000u);
        dwt_ctrl |= 1u;
    }
#endif

    if (g_profiler != nullptr) {
        g_profiler->~Profiler();
        g_profiler = nullptr;
    }

    g_cfg = cfg;
    const char* name = (cfg.target_name != nullptr && cfg.target_name[0] != '\0') ? cfg.target_name : "cortexm";
    const std::uint16_t init_rate = clamp_rate(cfg.rate_hz != 0u ? cfg.rate_hz : kDefaultRateHz);
    g_default_rate_hz = init_rate;
    g_tick_hz = cfg.tick_hz != 0u ? cfg.tick_hz : kDefaultTickHz;
    reset_decimators();

    // Placement new into static .bss storage (zero heap allocation).
    g_profiler = ::new (static_cast<void*>(g_profiler_storage))
        malgrind::Profiler(malgrind::TargetInfo{name, cfg.arch, cfg.cpu_hz, cfg.num_cores}, init_rate);

    g_parser.reset();
    g_hello_seq = 0;
    g_heap_seq = 0;
    g_flush_cycles = 0;
    g_initial_hello_sent = false;
    const std::uint32_t now_ms = g_cfg.millis(g_cfg.ctx);
    g_sampling_start_ms = now_ms;
    g_last_flush_ms = now_ms;
    g_last_heap_ms = now_ms;
    // Offset by kHelloMs so the first sleeping poll() emits a HELLO beacon immediately.
    g_last_hello_ms = static_cast<std::uint32_t>(now_ms - kHelloMs);
#ifdef MALGRIND_MEMCHECK
    g_mc.clear();
    g_alloc_seq = 0;
    g_error_seq = 0;
    g_scan_seq = 0;
    g_last_scan_ms = now_ms;
    g_scan_pending.store(false, std::memory_order_release);
    g_scan_followup_pending = false;
#endif

    g_analyses.store(cfg.start_sampling ? supported_caps() : 0u, std::memory_order_release);
    g_sampling.store(cfg.start_sampling, std::memory_order_release);
    g_initialized.store(true, std::memory_order_release);
    return true;
}

extern "C" void malgrind_cortexm_set_cpu_hz(std::uint32_t cpu_hz) noexcept {
    if (!g_initialized.load(std::memory_order_acquire) || g_profiler == nullptr) return;
    g_cfg.cpu_hz = cpu_hz;
    g_profiler->set_cpu_hz(cpu_hz);
}

extern "C" bool malgrind_cortexm_in_isr(std::uint8_t core_id) noexcept {
    return core_id < malgrind::kMaxCores && g_in_isr[core_id].load(std::memory_order_acquire);
}

extern "C" void malgrind_cortexm_sample_isr(std::uint8_t core_id, const ExceptionFrame* frame) noexcept {
    if (core_id >= malgrind::kMaxCores || frame == nullptr) return;
    if (!g_initialized.load(std::memory_order_acquire)) return;

    struct IsrScope {
        std::uint8_t core;
        explicit IsrScope(std::uint8_t c) noexcept : core(c) {
            g_in_isr[core].store(true, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
        ~IsrScope() noexcept {
            g_in_isr[core].store(false, std::memory_order_release);
        }
    } isr_scope(core_id);

    if (!g_initialized.load(std::memory_order_acquire)) return;
    if (!g_sampling.load(std::memory_order_acquire)) return;
    if ((g_analyses.load(std::memory_order_acquire) & malgrind::kCapSamples) == 0u) return;
    if (g_profiler == nullptr || core_id >= g_profiler->info().num_cores) return;

    // Bresenham fractional decimation when requested rate_hz < timer tick_hz.
    const std::uint16_t rate_hz = g_profiler->rate_hz();
    if (rate_hz < g_tick_hz && g_tick_hz > 0u) {
        const std::uint32_t acc = g_decim_acc[core_id] + rate_hz;
        if (acc < g_tick_hz) {
            g_decim_acc[core_id] = acc;
            return;
        }
        g_decim_acc[core_id] = acc - g_tick_hz;
    }

    const std::uint32_t t0 = read_cycles();

    std::uint32_t pcs[2]{};
    pcs[0] = frame->pc & ~1u;
    unsigned depth = 1;
    // Ignore 0 and ARM EXC_RETURN sentinels (0xFxxxxxxx) so only real return addresses remain.
    if (frame->lr != 0u && (frame->lr & 0xF0000000u) != 0xF0000000u) {
        pcs[1] = frame->lr & ~1u;
        depth = 2;
    }

    const std::uint32_t t1 = read_cycles();
    const std::uint32_t cycles = raw_delta_to_cycles(static_cast<std::uint32_t>(t1 - t0));
    g_profiler->record(core_id, pcs, depth, cycles);
}

extern "C" void malgrind_cortexm_poll() noexcept {
    if (!g_initialized.load(std::memory_order_acquire) || g_profiler == nullptr) return;

    if (g_cfg.read_bytes != nullptr) {
        std::uint8_t rx[64]{};
        for (int reads = 0; reads < 16; ++reads) {
            const std::size_t n = g_cfg.read_bytes(g_cfg.ctx, rx, sizeof(rx));
            if (n == 0u) break;
            const std::size_t bounded = n <= sizeof(rx) ? n : sizeof(rx);
            g_parser.feed(rx, bounded, handle_command);
            if (bounded < sizeof(rx)) break;
        }
    }

    const std::uint32_t now_ms = g_cfg.millis(g_cfg.ctx);
    const bool sampling = g_sampling.load(std::memory_order_acquire);

    // Emit an initial HELLO on the first poll even when start_sampling == true so the host learns caps/arch.
    if (!g_initial_hello_sent) {
        send_hello(sampling);
        g_last_hello_ms = now_ms;
    }

    if (sampling) {
        const std::uint32_t analyses = g_analyses.load(std::memory_order_acquire);
        if ((analyses & (malgrind::kCapSamples | malgrind::kCapAllocs | malgrind::kCapErrors)) != 0u &&
            static_cast<std::uint32_t>(now_ms - g_last_flush_ms) >= kFlushMs) {
            if ((analyses & malgrind::kCapSamples) != 0u) {
                flush_samples();
            }
#ifdef MALGRIND_MEMCHECK
            if ((analyses & (malgrind::kCapAllocs | malgrind::kCapErrors)) != 0u) {
                flush_memcheck(static_cast<std::uint32_t>(now_ms - g_sampling_start_ms), analyses);
            }
#endif
            g_last_flush_ms = g_cfg.millis(g_cfg.ctx);
        }
        if (g_cfg.heap_stats != nullptr && (analyses & malgrind::kCapHeap) != 0u &&
            static_cast<std::uint32_t>(now_ms - g_last_heap_ms) >= kHeapMs) {
            send_heap(now_ms);
            g_last_heap_ms = now_ms;
        }
#ifdef MALGRIND_MEMCHECK
        const bool is_isr = g_cfg.in_isr != nullptr && g_cfg.in_isr(g_cfg.ctx);
        if (!is_isr && g_cfg.collect_roots != nullptr && (analyses & malgrind::kCapAllocs) != 0u) {
            const bool requested = g_scan_pending.load(std::memory_order_acquire);
            const bool followup_due =
                g_scan_followup_pending && static_cast<std::int32_t>(now_ms - g_scan_followup_at_ms) >= 0;
            const bool periodic_due = static_cast<std::uint32_t>(now_ms - g_last_scan_ms) >= kScanMs;
            if (requested || followup_due || periodic_due) {
                if (requested) g_scan_pending.store(false, std::memory_order_release);
                run_cortexm_leak_scan(static_cast<std::uint32_t>(now_ms - g_sampling_start_ms));
                const std::uint32_t after_ms = g_cfg.millis(g_cfg.ctx);
                g_last_scan_ms = after_ms;
                if (requested) {
                    g_scan_followup_pending = true;
                    g_scan_followup_at_ms = static_cast<std::uint32_t>(after_ms + kScanGapMs);
                } else if (followup_due) {
                    g_scan_followup_pending = false;
                }
            }
        }
#endif
    } else {
        if (static_cast<std::uint32_t>(now_ms - g_last_hello_ms) >= kHelloMs) {
            send_hello(false);
            g_last_hello_ms = now_ms;
        }
    }
}

#ifdef MALGRIND_MEMCHECK
extern "C" void malgrind_cortexm_record_alloc(std::uintptr_t addr, std::size_t size, std::uint32_t ret_pc) noexcept {
    if (addr == 0u || !g_initialized.load(std::memory_order_acquire)) return;
    const std::uint32_t sz32 = size > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<std::uint32_t>(size);
    const std::uint32_t pc = ret_pc & ~1u;
    const bool record_event =
        g_sampling.load(std::memory_order_acquire) &&
        ((g_analyses.load(std::memory_order_acquire) & malgrind::kCapAllocs) != 0u);
    const std::uint32_t t_ms = record_event ? mc_elapsed_ms() : 0u;

    const std::uint32_t tok = mc_lock();
    g_mc.track_alloc(addr, sz32, pc);
    if (record_event) {
        malgrind::AllocEvent ev{};
        ev.op = 0u;
        ev.t_ms = t_ms;
        ev.addr = static_cast<std::uint32_t>(addr);
        ev.size = sz32;
        if (pc != 0u) {
            ev.depth = 1u;
            ev.pcs[0] = pc;
        }
        (void)g_mc.events.push_alloc(ev);
    }
    mc_unlock(tok);
}

extern "C" void malgrind_cortexm_record_free(std::uintptr_t addr) noexcept {
    if (addr == 0u || !g_initialized.load(std::memory_order_acquire)) return;
    const bool record_event =
        g_sampling.load(std::memory_order_acquire) &&
        ((g_analyses.load(std::memory_order_acquire) & malgrind::kCapAllocs) != 0u);
    const std::uint32_t t_ms = record_event ? mc_elapsed_ms() : 0u;

    const std::uint32_t tok = mc_lock();
    g_mc.track_free(addr);
    if (record_event) {
        malgrind::AllocEvent ev{};
        ev.op = 1u;
        ev.t_ms = t_ms;
        ev.addr = static_cast<std::uint32_t>(addr);
        ev.size = 0u;
        ev.depth = 0u;
        (void)g_mc.events.push_alloc(ev);
    }
    mc_unlock(tok);
}

extern "C" void malgrind_cortexm_record_error(std::uint8_t code, std::uint32_t arg, std::uint32_t ret_pc) noexcept {
    if (!g_initialized.load(std::memory_order_acquire)) return;
    if (!g_sampling.load(std::memory_order_acquire)) return;
    if ((g_analyses.load(std::memory_order_acquire) & malgrind::kCapErrors) == 0u) return;

    malgrind::ErrorEvent ev{};
    ev.t_ms = mc_elapsed_ms();
    ev.code = code;
    ev.arg = arg;
    const std::uint32_t pc = ret_pc & ~1u;
    if (pc != 0u) {
        ev.depth = 1u;
        ev.pcs[0] = pc;
    }

    const std::uint32_t tok = mc_lock();
    (void)g_mc.events.push_error(ev);
    mc_unlock(tok);
}

extern "C" void malgrind_cortexm_scratch_span(std::uintptr_t* begin, std::uintptr_t* end) noexcept {
    const std::uintptr_t b = reinterpret_cast<std::uintptr_t>(&g_mc);
    if (begin != nullptr) *begin = b;
    if (end != nullptr) *end = b + sizeof(g_mc);
}
#endif

namespace malgrind::platform {

namespace {

constexpr std::uint32_t kSystickSlotOffset = 15u * 4u;
constexpr std::uint32_t kSramLo = 0x20000000u;
constexpr std::uint32_t kSramHi = 0x40000000u;
constexpr std::uint32_t kMinTableAlign = 128u;
constexpr std::uint16_t kInsnBkpt0 = 0xBE00u; // SDK default for unhandled exceptions: a lockup without a debugger
constexpr std::uint16_t kInsnBranchSelf = 0xE7FEu; // `b .`

bool handler_locks_core(const SystickHookEnv& env, std::uint32_t handler) noexcept {
    const std::uint16_t first = env.read16(env.ctx, handler & ~1u);
    return first == kInsnBkpt0 || first == kInsnBranchSelf;
}

} // namespace

SystickHookStatus systick_hook_install(const SystickHookEnv& env, std::uint32_t wrap_fn, std::uint32_t noop_fn,
                                       std::uint32_t real_fn, std::uint32_t* next_out) noexcept {
    if (env.read32 == nullptr || env.write32 == nullptr || env.read16 == nullptr || env.set_vtor == nullptr ||
        next_out == nullptr) {
        return SystickHookStatus::BadTable;
    }
    const std::uint32_t wrap = wrap_fn | 1u;
    const std::uint32_t entries = 16u + env.irq_lines;
    const std::uint32_t prev = env.read32(env.ctx, env.vtor + kSystickSlotOffset);
    const bool already = (prev | 1u) == wrap;

    std::uint32_t chain = (already ? real_fn : prev) | 1u;
    if (chain == 1u || handler_locks_core(env, chain)) chain = noop_fn | 1u;
    *next_out = chain;
    if (already) return SystickHookStatus::AlreadyHooked;

    if (env.vtor >= kSramLo && env.vtor < kSramHi) { // writable table: patch the slot in place
        env.write32(env.ctx, env.vtor + kSystickSlotOffset, wrap);
        return SystickHookStatus::Hooked;
    }

    if (entries > env.copy_entries) return SystickHookStatus::TableTooLarge;
    std::uint32_t align = kMinTableAlign;
    while (align < entries * 4u) align <<= 1u;
    if ((env.copy_addr & (align - 1u)) != 0u) return SystickHookStatus::BadTable;

    for (std::uint32_t i = 0; i < entries; ++i) {
        env.write32(env.ctx, env.copy_addr + 4u * i, env.read32(env.ctx, env.vtor + 4u * i));
    }
    env.write32(env.ctx, env.copy_addr + kSystickSlotOffset, wrap);
    env.set_vtor(env.ctx, env.copy_addr);
    return SystickHookStatus::Hooked;
}

} // namespace malgrind::platform

#if defined(__arm__) || defined(__thumb__)

namespace {

constexpr std::uint32_t kScbVtor = 0xE000ED08u;
constexpr std::uint32_t kNvicIctr = 0xE000E004u;

// Covers STM32F1/F4 and RP2040 (<= 112 external lines); larger tables are refused, not truncated.
alignas(512) std::uint32_t g_vtable_ram[128];

std::uint32_t hw_read32(void*, std::uint32_t addr) { return *reinterpret_cast<const volatile std::uint32_t*>(addr); }
void hw_write32(void*, std::uint32_t addr, std::uint32_t value) {
    *reinterpret_cast<volatile std::uint32_t*>(addr) = value;
}
std::uint16_t hw_read16(void*, std::uint32_t addr) { return *reinterpret_cast<const volatile std::uint16_t*>(addr); }
void hw_set_vtor(void*, std::uint32_t table_addr) {
    *reinterpret_cast<volatile std::uint32_t*>(kScbVtor) = table_addr;
    __asm__ volatile("dsb\n\tisb" ::: "memory");
}

} // namespace

extern "C" malgrind::platform::SystickHookStatus malgrind_cortexm_install_systick_hook(
    std::uint32_t wrap_fn, std::uint32_t noop_fn, std::uint32_t real_fn, std::uint32_t* next_out) noexcept {
    malgrind::platform::SystickHookEnv env;
    env.read32 = &hw_read32;
    env.write32 = &hw_write32;
    env.read16 = &hw_read16;
    env.set_vtor = &hw_set_vtor;
    env.vtor = hw_read32(nullptr, kScbVtor);
    // ARMv6-M has no ICTR (reads 0), which also yields its fixed 32 lines.
    env.irq_lines = 32u * ((hw_read32(nullptr, kNvicIctr) & 0xFu) + 1u);
    env.copy_addr = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(g_vtable_ram));
    env.copy_entries = sizeof(g_vtable_ram) / sizeof(g_vtable_ram[0]);

    std::uint32_t primask = 0;
    __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(primask)::"memory");
    const auto status = malgrind::platform::systick_hook_install(env, wrap_fn, noop_fn, real_fn, next_out);
    __asm__ volatile("msr primask, %0" ::"r"(primask) : "memory");
    return status;
}

#else

extern "C" malgrind::platform::SystickHookStatus malgrind_cortexm_install_systick_hook(
    std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t*) noexcept {
    return malgrind::platform::SystickHookStatus::BadTable;
}

#endif
