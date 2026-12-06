// Leak test firmware: every function does ONE known thing with memory, so the Memcheck view can be checked against it.
// Build it with "Check memory errors" and wait ~10 s (two scans). Expected, by Location:
//
//   leak_definite     Definitely lost  64 B  more every 2 s  (the pointer is thrown away)
//   leak_indirect     Definitely lost  16 B  more every 3 s  (a node that owns a buffer; the node is thrown away)
//                     Indirectly lost  48 B  the same number of them (the buffer: only the lost node points at it)
//   leak_interior     Possibly lost   200 B  once            (only a pointer 16 bytes INTO the block is kept)
//   keep_global       nothing                                (a global points at it: still reachable)
//   keep_on_stack     nothing                                (only a local variable of a running task points at it)
//   churn             nothing                                (allocated and freed again at once)
//
// If a row of "nothing" shows up as a leak, the scan's roots are wrong; if a leak row is missing, the scan misses it.
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

constexpr const char* kTag = "leaks";

struct Node {
    char* buffer;
    std::uint32_t id;
    std::uint32_t pad[2];
};

char* g_kept;     // keep_global's block
char* g_interior; // points 16 bytes into leak_interior's block

// A dead stack slot still holding a thrown-away pointer would keep its block "reachable" (the scan reads the whole
// stack). Overwriting the stack below the caller after each leak keeps this test honest.
[[gnu::noinline]] void scrub_stack() {
    volatile char junk[1024];
    for (auto& c : junk) c = 0;
}

void touch(void* p, std::size_t n) { std::memset(p, 0x5a, n); } // the block is really used: not optimized away

[[gnu::noinline]] void leak_definite() {
    touch(std::malloc(64), 64); // the pointer is dropped on the spot
}

[[gnu::noinline]] void leak_indirect() {
    auto* node = static_cast<Node*>(std::malloc(sizeof(Node)));
    node->buffer = static_cast<char*>(std::malloc(48));
    node->id = 7;
    touch(node->buffer, 48);
    // `node` goes out of scope: the node is directly lost, the buffer only through it
}

[[gnu::noinline]] void leak_interior() {
    char* block = static_cast<char*>(std::malloc(200));
    touch(block, 200);
    g_interior = block + 16; // the start of the block is not stored anywhere
}

[[gnu::noinline]] void keep_global() {
    g_kept = static_cast<char*>(std::malloc(300));
    touch(g_kept, 300);
}

[[gnu::noinline]] void churn() {
    void* p = std::malloc(128);
    touch(p, 128);
    std::free(p);
}

// The only pointer to its block is a local of this running task: it lives on the task's stack, which the scan reaches
// through the task handle.
void stack_holder_task(void*) {
    volatile char* mine = static_cast<char*>(std::malloc(400));
    for (int i = 0; i < 400; ++i) mine[i] = 1;
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
}

void leaker_task(void*) {
    int round = 0;
    for (;; ++round) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (round % 2 == 0) leak_definite(), scrub_stack();
        if (round % 3 == 0) leak_indirect(), scrub_stack();
        if (round == 1) leak_interior(), scrub_stack();
        if (round % 10 == 0) ESP_LOGI(kTag, "round %d", round);
    }
}

void churn_task(void*) {
    for (;;) {
        churn();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

#ifdef BENCH_LIVE_BLOCKS
struct BenchBlock {
    BenchBlock* next;
    void* peer;
    std::uint32_t tag;
    std::uint8_t payload[48];
};

BenchBlock* g_bench_head = nullptr;
#ifdef EXT_RAM_BSS_ATTR
EXT_RAM_BSS_ATTR void* g_ext_bss_root = nullptr;
#endif

[[gnu::noinline]] void bench_leak_external() {
    if (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0) {
        void* p = heap_caps_malloc(128, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (p) touch(p, 128);
    }
}

void bench_populate_task(void*) {
    const bool has_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
#ifdef EXT_RAM_BSS_ATTR
    g_ext_bss_root = heap_caps_malloc(256, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (g_ext_bss_root) touch(g_ext_bss_root, 256);
#endif
    BenchBlock* prev = nullptr;
    int created = 0;
    for (int i = 0; i < BENCH_LIVE_BLOCKS; ++i) {
        const std::uint32_t caps = (has_psram && (i % 2 == 0))
                                       ? (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                                       : (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        auto* blk = static_cast<BenchBlock*>(heap_caps_malloc(sizeof(BenchBlock), caps));
        if (!blk && has_psram) {
            blk = static_cast<BenchBlock*>(heap_caps_malloc(sizeof(BenchBlock), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        }
        if (!blk) break;
        std::memset(blk, static_cast<int>(i & 0xff), sizeof(BenchBlock));
        blk->next = prev;
        blk->peer = prev ? static_cast<void*>(prev) : g_kept; // cross-region link between internal and external
        blk->tag = static_cast<std::uint32_t>(i);
        prev = blk;
        ++created;
        if ((i & 31) == 31) vTaskDelay(pdMS_TO_TICKS(10)); // pace allocations so event queue stays smooth
    }
    g_bench_head = prev;
    ESP_LOGI(kTag, "bench ready: %d/%d live blocks (psram=%d)", created, BENCH_LIVE_BLOCKS, has_psram ? 1 : 0);

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        bench_leak_external();
        scrub_stack();
    }
}
#endif

} // namespace

extern "C" void app_main() {
    keep_global();
    xTaskCreate(stack_holder_task, "stack_holder", 3072, nullptr, 3, nullptr);
    xTaskCreate(leaker_task, "leaker", 4096, nullptr, 3, nullptr);
    xTaskCreate(churn_task, "churn", 3072, nullptr, 3, nullptr);
#ifdef BENCH_LIVE_BLOCKS
    xTaskCreate(bench_populate_task, "bench_pop", 4096, nullptr, 2, nullptr);
#endif
}
