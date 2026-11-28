#include "malgrind/leakscan.hpp"

namespace malgrind {

namespace {

constexpr std::uint8_t kStart = 1, kInterior = 2, kScanned = 4, kPointedByLost = 8;
constexpr std::uint8_t kReached = kStart | kInterior;

// Index of the block holding `w`, or n.
std::size_t find(const ScanBlock* b, std::size_t n, std::uintptr_t w) noexcept {
    std::size_t lo = 0, hi = n; // first block starting after w
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (b[mid].addr <= w) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return n;
    const ScanBlock& c = b[lo - 1];
    return w - c.addr < (c.size ? c.size : 1) ? lo - 1 : n;
}

template <class Fn>
void each_word(std::uintptr_t begin, std::uintptr_t end, Fn&& fn) noexcept {
    constexpr std::uintptr_t kWord = sizeof(std::uintptr_t);
    begin = (begin + kWord - 1) & ~(kWord - 1);
    for (; begin + kWord <= end; begin += kWord) fn(begin, *reinterpret_cast<const std::uintptr_t*>(begin));
}

} // namespace

void leak_scan(ScanBlock* b, std::size_t n, const ScanRange* roots, std::size_t nroots, std::uint16_t* work) noexcept {
    for (std::size_t i = 0; i < n; ++i) {
        b[i].state = 0;
        b[i].min_ref = 0;
        b[i].ref_from = 0;
    }

    std::size_t top = 0;
    auto reach = [&](std::uintptr_t at, std::uintptr_t w) noexcept {
        const std::size_t i = find(b, n, w);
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
            work[top++] = static_cast<std::uint16_t>(i);
        }
    };
    for (std::size_t r = 0; r < nroots; ++r) each_word(roots[r].begin, roots[r].end, reach);
    while (top > 0) {
        const ScanBlock& t = b[work[--top]];
        each_word(t.scan_from > t.addr ? t.scan_from : t.addr, t.addr + t.size, reach);
    }

    // Lost blocks that another lost block points at are indirect.
    for (std::size_t j = 0; j < n; ++j) {
        if (b[j].state & kReached) continue;
        each_word(b[j].scan_from > b[j].addr ? b[j].scan_from : b[j].addr, b[j].addr + b[j].size, [&](std::uintptr_t, std::uintptr_t w) noexcept {
            const std::size_t i = find(b, n, w);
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
