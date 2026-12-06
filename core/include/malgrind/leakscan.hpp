#pragma once

// Valgrind-style leak classification by reachability (freestanding: no heap, no exceptions).
//
// The caller lists every live heap block (sorted by address) and the memory ranges that are roots (.data, .bss, ...).
// A conservative scan reads each aligned word of the roots and of every reached block: a word that points at a block
// (to its start or into it) reaches it. Blocks never reached are lost.

#include <cstddef>
#include <cstdint>

namespace malgrind {

inline constexpr std::uint8_t kLeakReachable = 0; // still reachable: a pointer to its start exists
inline constexpr std::uint8_t kLeakDefinite = 1;  // lost: nothing points at it (directly lost)
inline constexpr std::uint8_t kLeakIndirect = 2;  // lost: pointed at only by other lost blocks
inline constexpr std::uint8_t kLeakPossible = 3;  // reachable only through pointers into its middle

struct ScanBlock {
    std::uintptr_t addr = 0;    // start of the user region
    std::uintptr_t size = 0;
    std::uintptr_t scan_from = 0; // in: read the block's words only from here (a stack's live part); 0 = all of it
    std::uintptr_t min_ref = 0; // out: lowest interior pointer that reached it (0 if none)
    std::uintptr_t ref_from = 0; // out: address of the word that reached it first (0 if none): why is it not lost?
    std::uint8_t state = 0;     // in: 0. out: kLeak*
};

struct ScanRange {
    std::uintptr_t begin = 0;
    std::uintptr_t end = 0;
};

struct ScanOptions {
    void (*on_chunk)(void* ctx) = nullptr;
    void* chunk_ctx = nullptr;
    std::size_t chunk_words = 8192;
};

// `blocks[0..n)` sorted by address, not overlapping; `work` has room for n entries. Sets `state` and `min_ref`.
// ponytail: lost cycles come out all-indirect (no block is "the" leaked one); dead stack slots may keep a block
// reachable (a false negative, never a false leak).
void leak_scan(ScanBlock* blocks, std::size_t n, const ScanRange* roots, std::size_t nroots,
               std::uint32_t* work, ScanOptions opts = {}) noexcept;

} // namespace malgrind
