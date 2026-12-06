#include "malgrind/leakscan.hpp"

namespace malgrind {

namespace {

constexpr std::uint8_t kStart = 1, kInterior = 2, kScanned = 4, kPointedByLost = 8;
constexpr std::uint8_t kReached = kStart | kInterior;

constexpr std::size_t kFilterWords = 64; // 256 bytes on stack -> 2048 bits
constexpr std::size_t kFilterBits = kFilterWords * 32;
constexpr unsigned kGranuleShift = 4; // 16-byte granules

inline std::uintptr_t eff_size(const ScanBlock& c) noexcept {
    return c.size ? c.size : 1;
}

// Index of the block in [lo, hi) holding `w`, or `not_found`.
std::size_t find_range(const ScanBlock* b, std::size_t lo, std::size_t hi, std::uintptr_t w,
                       std::size_t not_found) noexcept {
    const std::size_t base = lo;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (b[mid].addr <= w) lo = mid + 1;
        else hi = mid;
    }
    if (lo == base) return not_found;
    const ScanBlock& c = b[lo - 1];
    return w - c.addr < eff_size(c) ? lo - 1 : not_found;
}

template <class Fn>
void each_word(std::uintptr_t begin, std::uintptr_t end, const ScanOptions& opts,
               std::size_t& scanned_since_chunk, Fn&& fn) noexcept {
    constexpr std::uintptr_t kWord = sizeof(std::uintptr_t);
    begin = (begin + kWord - 1) & ~(kWord - 1);
    if (begin + kWord > end) return;

    if (!opts.on_chunk || opts.chunk_words == 0) {
        for (; begin + kWord <= end; begin += kWord) {
            fn(begin, *reinterpret_cast<const std::uintptr_t*>(begin));
        }
        return;
    }

    while (begin + kWord <= end) {
        const std::size_t avail = static_cast<std::size_t>((end - begin) / kWord);
        const std::size_t rem = opts.chunk_words - scanned_since_chunk;
        const std::size_t take = avail < rem ? avail : rem;
        const std::uintptr_t stop = begin + take * kWord;
        for (; begin < stop; begin += kWord) {
            fn(begin, *reinterpret_cast<const std::uintptr_t*>(begin));
        }
        scanned_since_chunk += take;
        if (scanned_since_chunk >= opts.chunk_words) {
            scanned_since_chunk = 0;
            opts.on_chunk(opts.chunk_ctx);
        }
    }
}

} // namespace

void leak_scan(ScanBlock* b, std::size_t n, const ScanRange* roots, std::size_t nroots,
               std::uint32_t* work, ScanOptions opts) noexcept {
    if (n == 0) return;

    for (std::size_t i = 0; i < n; ++i) {
        b[i].state = 0;
        b[i].min_ref = 0;
        b[i].ref_from = 0;
    }

    // Partition sorted blocks into up to 2 disjoint address bands by the largest gap.
    std::size_t split = n;
    std::uintptr_t best_gap = 0;
    for (std::size_t i = 0; i + 1 < n; ++i) {
        const std::uintptr_t end_i = b[i].addr + eff_size(b[i]);
        if (b[i + 1].addr > end_i) {
            const std::uintptr_t gap = b[i + 1].addr - end_i;
            if (gap > best_gap) {
                best_gap = gap;
                split = i + 1;
            }
        }
    }

    const std::uintptr_t min0 = b[0].addr;
    std::uintptr_t max0 = min0;
    for (std::size_t i = 0; i < split; ++i) {
        const std::uintptr_t e = b[i].addr + eff_size(b[i]);
        if (e > max0) max0 = e;
    }
    const std::uintptr_t span0 = max0 - min0;

    std::uintptr_t min1 = min0;
    std::uintptr_t span1 = 0;
    if (split < n) {
        min1 = b[split].addr;
        std::uintptr_t max1 = min1;
        for (std::size_t i = split; i < n; ++i) {
            const std::uintptr_t e = b[i].addr + eff_size(b[i]);
            if (e > max1) max1 = e;
        }
        span1 = max1 - min1;
    }

    // Compact stack-allocated granule bitset filter (exact superset: never misses any byte of any block).
    std::uint32_t filter[kFilterWords]{};
    bool use_filter = true;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uintptr_t g0 = b[i].addr >> kGranuleShift;
        const std::uintptr_t g1 = (b[i].addr + eff_size(b[i]) - 1) >> kGranuleShift;
        if (g1 - g0 >= kFilterBits) {
            use_filter = false;
            break;
        }
        for (std::uintptr_t g = g0; g <= g1; ++g) {
            const std::size_t bit = static_cast<std::size_t>(g & (kFilterBits - 1));
            filter[bit >> 5] |= (std::uint32_t{1} << (bit & 31));
        }
    }

    auto lookup = [&](std::uintptr_t w) noexcept -> std::size_t {
        if (w - min0 < span0) {
            if (use_filter) {
                const std::size_t bit = static_cast<std::size_t>((w >> kGranuleShift) & (kFilterBits - 1));
                if ((filter[bit >> 5] & (std::uint32_t{1} << (bit & 31))) == 0) return n;
            }
            return find_range(b, 0, split, w, n);
        }
        if (w - min1 < span1) {
            if (use_filter) {
                const std::size_t bit = static_cast<std::size_t>((w >> kGranuleShift) & (kFilterBits - 1));
                if ((filter[bit >> 5] & (std::uint32_t{1} << (bit & 31))) == 0) return n;
            }
            return find_range(b, split, n, w, n);
        }
        return n;
    };

    std::size_t scanned_since_chunk = 0;
    std::size_t top = 0;
    auto reach = [&](std::uintptr_t at, std::uintptr_t w) noexcept {
        const std::size_t i = lookup(w);
        if (i == n) return;
        ScanBlock& t = b[i];
        if (t.ref_from == 0) t.ref_from = at;
        if (w == t.addr) {
            t.state |= kStart;
        } else {
            t.state |= kInterior;
            if (t.min_ref == 0 || w < t.min_ref) t.min_ref = w;
        }
        if (!(t.state & kScanned)) {
            t.state |= kScanned;
            work[top++] = static_cast<std::uint32_t>(i);
        }
    };
    for (std::size_t r = 0; r < nroots; ++r) {
        each_word(roots[r].begin, roots[r].end, opts, scanned_since_chunk, reach);
    }
    while (top > 0) {
        const ScanBlock& t = b[work[--top]];
        each_word(t.scan_from > t.addr ? t.scan_from : t.addr, t.addr + t.size, opts, scanned_since_chunk, reach);
    }

    // Lost blocks that another lost block points at are indirect.
    for (std::size_t j = 0; j < n; ++j) {
        if (b[j].state & kReached) continue;
        each_word(b[j].scan_from > b[j].addr ? b[j].scan_from : b[j].addr, b[j].addr + b[j].size,
                  opts, scanned_since_chunk, [&](std::uintptr_t, std::uintptr_t w) noexcept {
            const std::size_t i = lookup(w);
            if (i != n && i != j && !(b[i].state & kReached)) b[i].state |= kPointedByLost;
        });
    }

    for (std::size_t i = 0; i < n; ++i) {
        ScanBlock& t = b[i];
        if (t.state & kStart) t.state = kLeakReachable;
        else if (t.state & kInterior) t.state = kLeakPossible;
        else t.state = (t.state & kPointedByLost) ? kLeakIndirect : kLeakDefinite;
        if (t.state != kLeakPossible) t.min_ref = 0;
    }
}

} // namespace malgrind
