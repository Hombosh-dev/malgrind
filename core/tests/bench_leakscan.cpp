#include "malgrind/leakscan.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

struct Rng {
    std::uint64_t s = 0x9e3779b97f4a7c15ULL;
    std::uint64_t next() noexcept {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 0x2545f4914f6cdd1dULL;
    }
};

struct BenchCase {
    std::size_t n_blocks;
    int iterations;
};

struct BenchResult {
    double us_per_scan = 0.0;
    double ns_per_word = 0.0;
    std::size_t words_scanned = 0;
    std::size_t n_reachable = 0;
    std::size_t n_possible = 0;
    std::size_t n_indirect = 0;
    std::size_t n_definite = 0;
};

BenchResult run_case(const BenchCase& bc) {
    Rng rng{0x123456789abcdef0ULL ^ static_cast<std::uint64_t>(bc.n_blocks)};

    // Split blocks across two disjoint arenas with a large address gap between them.
    const std::size_t n0 = bc.n_blocks / 2;
    const std::size_t n1 = bc.n_blocks - n0;

    auto choose_size = [&](std::size_t i) -> std::size_t {
        if ((i % 37) == 0) return 1024;
        if ((i % 11) == 0) return 256;
        return 64 + (i % 4) * 32; // 64, 96, 128, 160
    };

    std::size_t bytes0 = 0;
    for (std::size_t i = 0; i < n0; ++i) bytes0 += choose_size(i) + 32;
    std::size_t bytes1 = 0;
    for (std::size_t i = 0; i < n1; ++i) bytes1 += choose_size(n0 + i) + 32;

    std::vector<std::uint8_t> arena0(bytes0 + 64, 0);
    std::vector<std::uint8_t> gap_guard(16 * 1024 * 1024, 0); // force a large gap between arenas
    std::vector<std::uint8_t> arena1(bytes1 + 64, 0);
    (void)gap_guard[0];

    std::vector<malgrind::ScanBlock> blocks;
    blocks.reserve(bc.n_blocks);

    auto populate_arena = [&](std::vector<std::uint8_t>& arena, std::size_t start_idx, std::size_t count) {
        std::size_t off = 16;
        for (std::size_t k = 0; k < count; ++k) {
            const std::size_t sz = choose_size(start_idx + k);
            // Align offset to word size.
            off = (off + sizeof(std::uintptr_t) - 1) & ~(sizeof(std::uintptr_t) - 1);
            std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(arena.data() + off);
            malgrind::ScanBlock sb{};
            sb.addr = addr;
            sb.size = sz;
            blocks.push_back(sb);

            // Fill >= 95% payload with non-pointer data (small ints, random values, ASCII).
            auto* words = reinterpret_cast<std::uintptr_t*>(arena.data() + off);
            const std::size_t nwords = sz / sizeof(std::uintptr_t);
            for (std::size_t w = 0; w < nwords; ++w) {
                const std::uint64_t r = rng.next();
                if ((r & 3) == 0) words[w] = static_cast<std::uintptr_t>(r & 0xFFFFu);
                else if ((r & 3) == 1) words[w] = static_cast<std::uintptr_t>(0x41424344u);
                else words[w] = static_cast<std::uintptr_t>(r);
            }
            off += sz + 16;
        }
    };

    populate_arena(arena0, 0, n0);
    populate_arena(arena1, n0, n1);

    std::sort(blocks.begin(), blocks.end(), [](const malgrind::ScanBlock& a, const malgrind::ScanBlock& b) {
        return a.addr < b.addr;
    });

    // Roots: 16 KB of root memory, mostly non-pointer payload, with root pointers into ~10% of blocks.
    constexpr std::size_t kRootWords = 2048;
    std::vector<std::uintptr_t> root_buf(kRootWords);
    for (std::size_t w = 0; w < kRootWords; ++w) {
        root_buf[w] = static_cast<std::uintptr_t>(rng.next());
    }

    auto write_word = [](std::uintptr_t addr, std::size_t word_idx, std::uintptr_t val) {
        auto* p = reinterpret_cast<std::uintptr_t*>(addr);
        p[word_idx] = val;
    };

    // Wire up:
    // - ~75% reachable via chains from roots (crossing bands)
    // - ~10% possible (interior pointers)
    // - ~15% lost (some definite, some indirect chains)
    const std::size_t n = blocks.size();
    const std::size_t n_reach_end = (n * 75) / 100;
    const std::size_t n_poss_end = (n * 85) / 100;

    std::size_t root_slot = 0;
    for (std::size_t i = 0; i < n_reach_end; ++i) {
        if ((i % 8) == 0 && root_slot < kRootWords) {
            root_buf[root_slot++] = blocks[i].addr;
        } else if (i > 0) {
            // Link from previous block (often across bands since sorted by addr, jump between halves)
            const std::size_t parent = (i + n_reach_end / 2) % i;
            write_word(blocks[parent].addr, 0, blocks[i].addr);
        }
    }
    for (std::size_t i = n_reach_end; i < n_poss_end; ++i) {
        if (root_slot < kRootWords && blocks[i].size > 16) {
            root_buf[root_slot++] = blocks[i].addr + 8; // interior pointer
        }
    }
    for (std::size_t i = n_poss_end; i + 1 < n; i += 2) {
        // Definite leak `i` pointing to indirect leak `i + 1`.
        write_word(blocks[i].addr, 0, blocks[i + 1].addr);
    }

    malgrind::ScanRange root_range{
        reinterpret_cast<std::uintptr_t>(root_buf.data()),
        reinterpret_cast<std::uintptr_t>(root_buf.data() + root_buf.size()),
    };

    // Compute approximate total words scanned per scan (roots + all blocks).
    std::size_t total_words = root_buf.size();
    for (const auto& b : blocks) total_words += b.size / sizeof(std::uintptr_t);

    std::vector<std::uint32_t> work(n);

    // Warmup
    malgrind::leak_scan(blocks.data(), n, &root_range, 1, work.data());

    const auto t0 = std::chrono::steady_clock::now();
    for (int it = 0; it < bc.iterations; ++it) {
        malgrind::leak_scan(blocks.data(), n, &root_range, 1, work.data());
    }
    const auto t1 = std::chrono::steady_clock::now();

    const double total_us = std::chrono::duration<double, std::micro>(t1 - t0).count();

    BenchResult res{};
    res.us_per_scan = total_us / static_cast<double>(bc.iterations);
    res.words_scanned = total_words;
    res.ns_per_word = (res.us_per_scan * 1000.0) / static_cast<double>(total_words);
    for (const auto& b : blocks) {
        switch (b.state) {
            case malgrind::kLeakReachable: ++res.n_reachable; break;
            case malgrind::kLeakPossible: ++res.n_possible; break;
            case malgrind::kLeakIndirect: ++res.n_indirect; break;
            case malgrind::kLeakDefinite: ++res.n_definite; break;
        }
    }
    return res;
}

} // namespace

int main() {
    const BenchCase cases[] = {
        {100, 2000},
        {1000, 300},
        {5000, 60},
        {50000, 5},
    };
    std::printf("%-8s %-10s %-12s %-10s %s\n", "blocks", "words", "us/scan", "ns/word", "R/P/I/D");
    for (const auto& c : cases) {
        const auto r = run_case(c);
        std::printf("%-8zu %-10zu %-12.2f %-10.2f %zu/%zu/%zu/%zu\n",
                    c.n_blocks, r.words_scanned, r.us_per_scan, r.ns_per_word,
                    r.n_reachable, r.n_possible, r.n_indirect, r.n_definite);
    }
    return 0;
}
