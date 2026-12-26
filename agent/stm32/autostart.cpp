// Starts and drives the Cortex-M profiler agent on STM32 without modifying user files.
//
// Initialization runs lazily on the first SysTick interrupt rather than in a [[gnu::constructor]],
// because pre-main constructors execute before SystemClock_Config(), HAL_Init(), and peripheral setup.
// SysTick_Handler is wrapped via `-Wl,--wrap=SysTick_Handler` so we extract the hardware-stacked
// ExceptionFrame before any compiler prologue alters SP/LR and then tail-chain __real_SysTick_Handler.
// `--wrap` alone cannot redirect the vector table (see malgrind_stm32_boot_hook), so a constructor patches vector
// slot 15 via malgrind_cortexm_install_systick_hook(). If firmware later relocates SCB->VTOR into SRAM
// (>= 0x20000000), we also patch entry #15 there and chain the previous handler cleanly.
#include "malgrind/platform/cortexm.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

#if (defined(__arm__) || defined(__thumb__)) && __has_include(<malloc.h>)
#include <malloc.h>
#define MALGRIND_STM32_HAS_MALLINFO 1
#else
#define MALGRIND_STM32_HAS_MALLINFO 0
#endif

#if defined(ARDUINO)
#include <Arduino.h>
#elif defined(USE_HAL_DRIVER)
#if __has_include("stm32f0xx_hal.h")
#include "stm32f0xx_hal.h"
#elif __has_include("stm32f1xx_hal.h")
#include "stm32f1xx_hal.h"
#elif __has_include("stm32f2xx_hal.h")
#include "stm32f2xx_hal.h"
#elif __has_include("stm32f3xx_hal.h")
#include "stm32f3xx_hal.h"
#elif __has_include("stm32f4xx_hal.h")
#include "stm32f4xx_hal.h"
#elif __has_include("stm32f7xx_hal.h")
#include "stm32f7xx_hal.h"
#elif __has_include("stm32g0xx_hal.h")
#include "stm32g0xx_hal.h"
#elif __has_include("stm32g4xx_hal.h")
#include "stm32g4xx_hal.h"
#elif __has_include("stm32h7xx_hal.h")
#include "stm32h7xx_hal.h"
#elif __has_include("stm32l0xx_hal.h")
#include "stm32l0xx_hal.h"
#elif __has_include("stm32l1xx_hal.h")
#include "stm32l1xx_hal.h"
#elif __has_include("stm32l4xx_hal.h")
#include "stm32l4xx_hal.h"
#elif __has_include("stm32l5xx_hal.h")
#include "stm32l5xx_hal.h"
#elif __has_include("stm32u5xx_hal.h")
#include "stm32u5xx_hal.h"
#elif __has_include("stm32wbxx_hal.h")
#include "stm32wbxx_hal.h"
#elif __has_include("stm32wlxx_hal.h")
#include "stm32wlxx_hal.h"
#endif
#endif

#ifndef MALGRIND_RATE_HZ
#define MALGRIND_RATE_HZ 997
#endif

#ifndef MALGRIND_START_SAMPLING
#define MALGRIND_START_SAMPLING 1
#endif

#ifndef MALGRIND_STM32_ARDUINO_SERIAL
#define MALGRIND_STM32_ARDUINO_SERIAL Serial
#endif

// Marker searched by the host (kStm32AgentMarkerV2) so flash backup skips images that already hold the agent.
extern "C" [[gnu::used]] const char malgrind_agent_marker[] = "malgrind-agent-v2";

// Weak hooks allowing firmware/board code to customize UART transport, clock/timebase, or polling.
extern "C" {
[[gnu::weak]] void malgrind_stm32_write(const std::uint8_t* data, std::size_t len);
[[gnu::weak]] std::size_t malgrind_stm32_read(std::uint8_t* dst, std::size_t cap);
[[gnu::weak]] std::uint32_t malgrind_stm32_cpu_hz();
[[gnu::weak]] std::uint32_t malgrind_stm32_millis();
void malgrind_stm32_poll() noexcept;
}

#if defined(USE_HAL_DRIVER) && defined(HAL_UART_MODULE_ENABLED)
extern "C" {
[[gnu::weak]] extern UART_HandleTypeDef huart1;
[[gnu::weak]] extern UART_HandleTypeDef huart2;
[[gnu::weak]] extern UART_HandleTypeDef huart3;
[[gnu::weak]] extern UART_HandleTypeDef huart4;
[[gnu::weak]] extern UART_HandleTypeDef huart5;
[[gnu::weak]] extern UART_HandleTypeDef huart6;
[[gnu::weak]] extern UART_HandleTypeDef hlpuart1;
[[gnu::weak]] UART_HandleTypeDef* malgrind_stm32_uart() {
#ifdef MALGRIND_STM32_UART_HANDLE
    UART_HandleTypeDef* const selected = &MALGRIND_STM32_UART_HANDLE;
    if (selected != nullptr && selected->Instance != nullptr && selected->gState != HAL_UART_STATE_RESET) {
        return selected;
    }
    return nullptr;
#else
    UART_HandleTypeDef* const candidates[] = {&huart2, &huart3, &huart1, &huart4, &huart5, &huart6, &hlpuart1};
    for (UART_HandleTypeDef* h : candidates) {
        if (h != nullptr && h->Instance != nullptr && h->gState != HAL_UART_STATE_RESET) {
            return h;
        }
    }
    return nullptr;
#endif
}
}
#endif

#if defined(__arm__) || defined(__thumb__)
extern "C" {
[[gnu::weak]] extern std::uint32_t SystemCoreClock;
[[gnu::weak]] extern char _end;
[[gnu::weak]] extern char _estack;
#ifdef MALGRIND_MEMCHECK
[[gnu::weak]] extern char _sdata;
[[gnu::weak]] extern char _edata;
[[gnu::weak]] extern char _sbss;
[[gnu::weak]] extern char _ebss;
#endif
void __wrap_SysTick_Handler() noexcept;
void __real_SysTick_Handler() noexcept;
void malgrind_stm32_noop_systick() noexcept;
}
#endif

namespace {

constexpr std::uint32_t kIsrPollGateMs = 50;
constexpr std::uint32_t kMainPollLeaseMs = 500;
constexpr std::uint32_t kBootClockReinitWindowMs = 500;
constexpr std::size_t kTxRingSize = 2048; // power of two
constexpr std::uint32_t kScbVtorAddr = 0xE000ED08u;
constexpr std::uint32_t kSramBaseAddr = 0x20000000u;
constexpr std::size_t kSysTickVectorIndex = 15;

constexpr std::uint16_t kInitRateHz =
    (MALGRIND_RATE_HZ) != 0 ? static_cast<std::uint16_t>(MALGRIND_RATE_HZ) : static_cast<std::uint16_t>(997);
constexpr bool kStartSampling = (MALGRIND_START_SAMPLING) != 0;

#if defined(__ARM_ARCH_6M__) || defined(__ARM_ARCH_8M_BASE__)
constexpr bool kHasDwtCyccnt = false;
constexpr malgrind::Arch kStm32Arch = malgrind::Arch::ArmV6M;
#else
constexpr bool kHasDwtCyccnt = true;
constexpr malgrind::Arch kStm32Arch = malgrind::Arch::ArmV7M;
#endif

std::atomic<std::uint32_t> g_tick_ms{0};
std::atomic<std::uint32_t> g_last_isr_poll_ms{0};
std::atomic<std::uint32_t> g_last_main_poll_ms{0};
std::atomic<bool> g_has_main_poll{false};
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_in_poll{false};
std::uint32_t g_init_cpu_hz = 0;

// Non-blocking 2 KiB TX ring buffer used when polling from SysTick ISR so UART never blocks in ISR.
std::uint8_t g_tx_ring[kTxRingSize]{};
std::uint16_t g_tx_head = 0;
std::uint16_t g_tx_tail = 0;
bool g_tx_draining = false;

#if defined(__arm__) || defined(__thumb__)
extern "C" {
[[gnu::used]] std::uint32_t malgrind_stm32_next_systick = 0;
}
std::uint32_t g_patched_vtor = 0;
#endif

// PRIMASK-guarded helpers so ARMv6-M / ARMv8-M Baseline (STM32F0/G0/L0) link without libatomic.
inline std::uint32_t irq_save() noexcept {
#if defined(__arm__) || defined(__thumb__)
    std::uint32_t primask = 0;
    __asm__ volatile("mrs %0, primask\ncpsid i" : "=r"(primask)::"memory");
    return primask;
#else
    return 0u;
#endif
}

inline void irq_restore(std::uint32_t primask) noexcept {
#if defined(__arm__) || defined(__thumb__)
    __asm__ volatile("msr primask, %0" ::"r"(primask) : "memory");
#else
    (void)primask;
#endif
}

inline std::uint32_t tick_inc() noexcept {
#if defined(__ARM_ARCH_6M__) || defined(__ARM_ARCH_8M_BASE__)
    const std::uint32_t primask = irq_save();
    const std::uint32_t next = g_tick_ms.load(std::memory_order_relaxed) + 1u;
    g_tick_ms.store(next, std::memory_order_relaxed);
    irq_restore(primask);
    return next;
#else
    return g_tick_ms.fetch_add(1u, std::memory_order_relaxed) + 1u;
#endif
}

inline bool try_enter_poll() noexcept {
#if defined(__ARM_ARCH_6M__) || defined(__ARM_ARCH_8M_BASE__)
    const std::uint32_t primask = irq_save();
    const bool busy = g_in_poll.load(std::memory_order_relaxed);
    if (!busy) {
        g_in_poll.store(true, std::memory_order_relaxed);
    }
    irq_restore(primask);
    return !busy;
#else
    return !g_in_poll.exchange(true, std::memory_order_acq_rel);
#endif
}

inline void exit_poll() noexcept {
    g_in_poll.store(false, std::memory_order_release);
}

inline bool in_isr_context() noexcept {
#if defined(__arm__) || defined(__thumb__)
    std::uint32_t ipsr = 0;
    __asm__ volatile("mrs %0, ipsr" : "=r"(ipsr));
    return (ipsr & 0x1FFu) != 0u;
#else
    return false;
#endif
}

std::size_t tx_ring_push(const std::uint8_t* data, std::size_t len) noexcept {
    const std::uint32_t primask = irq_save();
    std::size_t pushed = 0;
    while (pushed < len) {
        const std::uint16_t next = static_cast<std::uint16_t>((g_tx_head + 1u) & (kTxRingSize - 1u));
        if (next == g_tx_tail) break;
        g_tx_ring[g_tx_head] = data[pushed++];
        g_tx_head = next;
    }
    irq_restore(primask);
    return pushed;
}

bool tx_ring_empty() noexcept {
    const std::uint32_t primask = irq_save();
    const bool empty = (g_tx_head == g_tx_tail);
    irq_restore(primask);
    return empty;
}

std::size_t tx_ring_peek(std::uint8_t* out, std::size_t max_n) noexcept {
    const std::uint32_t primask = irq_save();
    std::uint16_t tail = g_tx_tail;
    std::size_t n = 0;
    while (n < max_n && g_tx_head != tail) {
        out[n++] = g_tx_ring[tail];
        tail = static_cast<std::uint16_t>((tail + 1u) & (kTxRingSize - 1u));
    }
    irq_restore(primask);
    return n;
}

void tx_ring_consume(std::size_t n) noexcept {
    const std::uint32_t primask = irq_save();
    while (n > 0u && g_tx_head != g_tx_tail) {
        g_tx_tail = static_cast<std::uint16_t>((g_tx_tail + 1u) & (kTxRingSize - 1u));
        --n;
    }
    irq_restore(primask);
}

struct TxDrainGuard {
    bool active;
    TxDrainGuard() noexcept {
        const std::uint32_t primask = irq_save();
        active = !g_tx_draining;
        if (active) g_tx_draining = true;
        irq_restore(primask);
    }
    ~TxDrainGuard() noexcept {
        if (!active) return;
        const std::uint32_t primask = irq_save();
        g_tx_draining = false;
        irq_restore(primask);
    }
};

#if defined(USE_HAL_DRIVER) && defined(HAL_UART_MODULE_ENABLED)
template <class UartReg>
inline void hal_uart_write_byte(UartReg* reg, std::uint8_t b) noexcept {
    if constexpr (requires { reg->TDR; }) {
        reg->TDR = b;
    } else {
        reg->DR = b;
    }
}

template <class UartReg>
inline std::uint8_t hal_uart_read_byte(UartReg* reg) noexcept {
    if constexpr (requires { reg->RDR; }) {
        return static_cast<std::uint8_t>(reg->RDR & 0xFFu);
    } else {
        return static_cast<std::uint8_t>(reg->DR & 0xFFu);
    }
}
#endif

void tx_ring_drain_nonblocking() noexcept {
    TxDrainGuard guard;
    if (!guard.active || tx_ring_empty()) return;
#if defined(ARDUINO) && !defined(NO_SERIAL)
    if (MALGRIND_STM32_ARDUINO_SERIAL) {
        const int avail = MALGRIND_STM32_ARDUINO_SERIAL.availableForWrite();
        if (avail > 0) {
            std::uint8_t batch[64]{};
            const std::size_t want = static_cast<std::size_t>(avail) < sizeof(batch) ? static_cast<std::size_t>(avail)
                                                                                     : sizeof(batch);
            const std::size_t n = tx_ring_peek(batch, want);
            if (n > 0u) {
                const std::size_t written = MALGRIND_STM32_ARDUINO_SERIAL.write(batch, n);
                tx_ring_consume(written);
            }
        }
    }
#elif defined(USE_HAL_DRIVER) && defined(HAL_UART_MODULE_ENABLED)
    UART_HandleTypeDef* const h = malgrind_stm32_uart();
    if (h != nullptr && h->Instance != nullptr && h->gState != HAL_UART_STATE_RESET) {
        // Bound register writes per drain so we never spin in ISR waiting on baud clock.
        for (unsigned burst = 0; burst < 16u; ++burst) {
            if (!__HAL_UART_GET_FLAG(h, UART_FLAG_TXE)) break;
            std::uint8_t b = 0;
            if (tx_ring_peek(&b, 1u) == 0u) break;
            tx_ring_consume(1u);
            hal_uart_write_byte(h->Instance, b);
        }
    }
#endif
}

void maybe_patch_ram_vtor() noexcept {
#if defined(__arm__) || defined(__thumb__)
    const std::uint32_t vtor = *reinterpret_cast<const volatile std::uint32_t*>(kScbVtorAddr);
    if (vtor < kSramBaseAddr || vtor == g_patched_vtor) return;
    volatile std::uint32_t* const table = reinterpret_cast<volatile std::uint32_t*>(vtor);
    const std::uint32_t wrap_addr = reinterpret_cast<std::uintptr_t>(&__wrap_SysTick_Handler) | 1u;
    const std::uint32_t current = table[kSysTickVectorIndex];
    if (current != wrap_addr) {
        const std::uint32_t primask = irq_save();
        malgrind_stm32_next_systick = current;
        table[kSysTickVectorIndex] = wrap_addr;
        __asm__ volatile("dsb\nisb" ::: "memory");
        irq_restore(primask);
    }
    g_patched_vtor = vtor;
#endif
}

#if defined(__arm__) || defined(__thumb__)
// `--wrap=SysTick_Handler` does not reach the vector table (startup_*.S defines the table and a weak alias of the
// handler in one object), so the vector slot is patched explicitly. This only touches the vector table: profiler
// initialization stays lazy (first SysTick) because HAL_Init()/SystemClock_Config() have not run yet here.
[[gnu::constructor, gnu::used]] void malgrind_stm32_boot_hook() noexcept {
    (void)malgrind_cortexm_install_systick_hook(
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&__wrap_SysTick_Handler)),
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&malgrind_stm32_noop_systick)),
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&__real_SysTick_Handler)),
        &malgrind_stm32_next_systick);
}
#endif

std::size_t heap_stats_cb(void*, malgrind::HeapRegion* out, std::size_t max_n) noexcept {
#if MALGRIND_STM32_HAS_MALLINFO
    if (out == nullptr || max_n == 0u) return 0u;
    const struct mallinfo mi = mallinfo();
    const std::uint32_t used = mi.uordblks > 0 ? static_cast<std::uint32_t>(mi.uordblks) : 0u;
    const std::uint32_t free_in_arena = mi.fordblks > 0 ? static_cast<std::uint32_t>(mi.fordblks) : 0u;
    std::uint32_t total = mi.arena > 0 ? static_cast<std::uint32_t>(mi.arena) : (used + free_in_arena);
#if defined(__arm__) || defined(__thumb__)
    if (&_end != nullptr && &_estack != nullptr && &_estack > &_end) {
        const std::uintptr_t span = static_cast<std::uintptr_t>(&_estack - &_end);
        if (span > total) total = static_cast<std::uint32_t>(span);
    }
#endif
    const std::uint32_t free_bytes = total > used ? static_cast<std::uint32_t>(total - used) : free_in_arena;
    out[0] = malgrind::HeapRegion{
        .region = malgrind::kHeapInternal,
        .total = total,
        .free = free_bytes,
        .min_free = free_bytes,
        .largest = free_bytes,
    };
    return 1u;
#else
    (void)out;
    (void)max_n;
    return 0u;
#endif
}

void write_cb(void*, const std::uint8_t* data, std::size_t len) {
    if (malgrind_stm32_write != nullptr) {
        malgrind_stm32_write(data, len);
    }
}

std::size_t read_cb(void*, std::uint8_t* dst, std::size_t cap) {
    if (malgrind_stm32_read != nullptr) {
        return malgrind_stm32_read(dst, cap);
    }
    return 0;
}

std::uint32_t millis_cb(void*) {
    if (malgrind_stm32_millis != nullptr) {
        return malgrind_stm32_millis();
    }
    return g_tick_ms.load(std::memory_order_relaxed);
}

std::uint32_t detect_cpu_hz() noexcept {
    if (malgrind_stm32_cpu_hz != nullptr) {
        const std::uint32_t custom = malgrind_stm32_cpu_hz();
        if (custom != 0u) return custom;
    }
#if defined(__arm__) || defined(__thumb__)
    if (&SystemCoreClock != nullptr && SystemCoreClock != 0u) {
        return SystemCoreClock;
    }
#endif
#ifdef F_CPU
    return static_cast<std::uint32_t>(F_CPU);
#else
    return 0u;
#endif
}

bool init_agent(std::uint32_t cpu_hz) noexcept {
    CortexMConfig cfg{};
    cfg.target_name = "stm32";
    cfg.cpu_hz = cpu_hz;
    cfg.rate_hz = kInitRateHz;
    cfg.start_sampling = kStartSampling;
    cfg.num_cores = 1;
    cfg.has_dwt_cyccnt = kHasDwtCyccnt;
    cfg.ctx = nullptr;
    cfg.write_bytes = write_cb;
    cfg.read_bytes = read_cb;
    cfg.cycle_counter = nullptr;
    cfg.millis = millis_cb;
    cfg.on_state_change = nullptr;
    cfg.arch = kStm32Arch;
    cfg.tick_hz = 1000;
#if MALGRIND_STM32_HAS_MALLINFO
    cfg.heap_stats = heap_stats_cb;
#endif
#ifdef MALGRIND_MEMCHECK
    cfg.lock = [](void*) noexcept -> std::uint32_t { return irq_save(); };
    cfg.unlock = [](void*, std::uint32_t tok) noexcept { irq_restore(tok); };
    cfg.in_isr = [](void*) noexcept -> bool { return in_isr_context(); };
    cfg.time_us = [](void*) noexcept -> std::uint32_t {
#if (defined(__arm__) || defined(__thumb__)) && !defined(__ARM_ARCH_6M__) && !defined(__ARM_ARCH_8M_BASE__)
        if (kHasDwtCyccnt && g_init_cpu_hz >= 1'000'000u) {
            const std::uint32_t cyc = *reinterpret_cast<const volatile std::uint32_t*>(0xE0001004u);
            return cyc / (g_init_cpu_hz / 1'000'000u);
        }
#endif
        return millis_cb(nullptr) * 1000u;
    };
    cfg.collect_roots = [](void*, malgrind::ScanRange* out, std::size_t max_n) noexcept -> std::size_t {
        std::size_t n = 0;
        std::uintptr_t mc_b = 0, mc_e = 0;
        malgrind_cortexm_scratch_span(&mc_b, &mc_e);
        const std::uintptr_t tx_b = reinterpret_cast<std::uintptr_t>(g_tx_ring);
        const std::uintptr_t tx_e = tx_b + sizeof(g_tx_ring);

        auto add_excluding = [&](std::uintptr_t b, std::uintptr_t e) noexcept {
            if (e <= b || n >= max_n) return;
            // Subtract up to 2 skip spans (mc_b..mc_e and tx_b..tx_e).
            malgrind::ScanRange segs[4]{{b, e}};
            std::size_t nsegs = 1;
            const malgrind::ScanRange skips[2]{{mc_b, mc_e}, {tx_b, tx_e}};
            for (const auto& sk : skips) {
                if (sk.end <= sk.begin) continue;
                malgrind::ScanRange next[4]{};
                std::size_t nnext = 0;
                for (std::size_t i = 0; i < nsegs; ++i) {
                    const auto& s = segs[i];
                    if (sk.end <= s.begin || sk.begin >= s.end) {
                        if (nnext < 4u) next[nnext++] = s;
                    } else {
                        if (sk.begin > s.begin && nnext < 4u) next[nnext++] = {s.begin, sk.begin};
                        if (sk.end < s.end && nnext < 4u) next[nnext++] = {sk.end, s.end};
                    }
                }
                nsegs = nnext;
                for (std::size_t i = 0; i < nsegs; ++i) segs[i] = next[i];
            }
            for (std::size_t i = 0; i < nsegs && n < max_n; ++i) out[n++] = segs[i];
        };

#if defined(__arm__) || defined(__thumb__)
        if (&_sdata != nullptr && &_edata != nullptr && &_edata > &_sdata) {
            add_excluding(reinterpret_cast<std::uintptr_t>(&_sdata), reinterpret_cast<std::uintptr_t>(&_edata));
        }
        if (&_sbss != nullptr && &_ebss != nullptr && &_ebss > &_sbss) {
            add_excluding(reinterpret_cast<std::uintptr_t>(&_sbss), reinterpret_cast<std::uintptr_t>(&_ebss));
        }
        if (&_estack != nullptr) {
            volatile std::uintptr_t sp_probe = 0;
            const std::uintptr_t sp = reinterpret_cast<std::uintptr_t>(&sp_probe);
            const std::uintptr_t top = reinterpret_cast<std::uintptr_t>(&_estack);
            if (top > sp && n < max_n) out[n++] = {sp, top};
        }
#else
        (void)add_excluding;
#endif
        return n;
    };
#endif
    return malgrind_cortexm_init(cfg);
}

#ifdef MALGRIND_MEMCHECK
int g_alloc_hook_depth = 0;

struct AllocHookGuard {
    bool active;
    AllocHookGuard() noexcept {
        const std::uint32_t primask = irq_save();
        active = (g_alloc_hook_depth++ == 0);
        irq_restore(primask);
    }
    ~AllocHookGuard() noexcept {
        const std::uint32_t primask = irq_save();
        --g_alloc_hook_depth;
        irq_restore(primask);
    }
};

void maybe_coop_poll() noexcept {
    if (in_isr_context() || !g_initialized.load(std::memory_order_acquire)) return;
    const std::uint32_t now_ms = g_tick_ms.load(std::memory_order_relaxed);
    const std::uint32_t last_main = g_last_main_poll_ms.load(std::memory_order_relaxed);
    if (!g_has_main_poll.load(std::memory_order_acquire) ||
        static_cast<std::uint32_t>(now_ms - last_main) >= kIsrPollGateMs) {
        malgrind_stm32_poll();
    }
}
#endif

} // namespace

extern "C" [[gnu::weak]] void malgrind_stm32_write(const std::uint8_t* data, std::size_t len) {
    if (data == nullptr || len == 0u) return;
    if (in_isr_context()) {
        // Never block in SysTick ISR: enqueue into the 2 KiB ring and drain what the UART accepts now.
        tx_ring_drain_nonblocking();
        tx_ring_push(data, len);
        tx_ring_drain_nonblocking();
        return;
    }

    TxDrainGuard guard;
    if (!guard.active) {
        tx_ring_push(data, len);
        return;
    }
#if defined(ARDUINO) && !defined(NO_SERIAL)
    if (!MALGRIND_STM32_ARDUINO_SERIAL) return;
    std::uint8_t batch[64]{};
    for (std::size_t drained = 0; drained < kTxRingSize;) {
        const std::size_t n = tx_ring_peek(batch, sizeof(batch));
        if (n == 0u) break;
        const std::size_t written = MALGRIND_STM32_ARDUINO_SERIAL.write(batch, n);
        tx_ring_consume(written);
        if (written == 0u) break;
        drained += written;
    }
    if (!tx_ring_empty()) {
        tx_ring_push(data, len);
        return;
    }
    MALGRIND_STM32_ARDUINO_SERIAL.write(data, len);
#elif defined(USE_HAL_DRIVER) && defined(HAL_UART_MODULE_ENABLED)
    UART_HandleTypeDef* const h = malgrind_stm32_uart();
    if (h == nullptr || h->Instance == nullptr || h->gState != HAL_UART_STATE_READY) {
        tx_ring_push(data, len);
        return;
    }
    std::uint8_t batch[64]{};
    bool drain_ok = true;
    for (std::size_t drained = 0; drained < kTxRingSize;) {
        const std::size_t n = tx_ring_peek(batch, sizeof(batch));
        if (n == 0u) break;
        if (HAL_UART_Transmit(h, batch, static_cast<std::uint16_t>(n), 100u) != HAL_OK) {
            drain_ok = false;
            break;
        }
        tx_ring_consume(n);
        drained += n;
    }
    if (!drain_ok || !tx_ring_empty()) {
        tx_ring_push(data, len);
        return;
    }
    std::size_t sent = 0;
    while (sent < len) {
        const std::size_t rem = len - sent;
        const std::uint16_t chunk = rem > 0xFFFFu ? static_cast<std::uint16_t>(0xFFFFu) : static_cast<std::uint16_t>(rem);
        if (HAL_UART_Transmit(h, const_cast<std::uint8_t*>(data + sent), chunk, 100u) != HAL_OK) {
            break;
        }
        sent += chunk;
    }
#else
    (void)data;
    (void)len;
#endif
}

extern "C" [[gnu::weak]] std::size_t malgrind_stm32_read(std::uint8_t* dst, std::size_t cap) {
    if (dst == nullptr || cap == 0u) return 0u;
#if defined(ARDUINO) && !defined(NO_SERIAL)
    if (!MALGRIND_STM32_ARDUINO_SERIAL) return 0u;
    std::size_t n = 0;
    while (n < cap && MALGRIND_STM32_ARDUINO_SERIAL.available() > 0) {
        const int ch = MALGRIND_STM32_ARDUINO_SERIAL.read();
        if (ch < 0) break;
        dst[n++] = static_cast<std::uint8_t>(ch);
    }
    return n;
#elif defined(USE_HAL_DRIVER) && defined(HAL_UART_MODULE_ENABLED)
    UART_HandleTypeDef* const h = malgrind_stm32_uart();
    if (h == nullptr || h->Instance == nullptr || h->gState == HAL_UART_STATE_RESET) return 0u;
    if (in_isr_context()) {
        std::size_t n = 0;
        while (n < cap && __HAL_UART_GET_FLAG(h, UART_FLAG_RXNE)) {
            dst[n++] = hal_uart_read_byte(h->Instance);
        }
        return n;
    }
    if (h->RxState != HAL_UART_STATE_READY) return 0u;
    std::size_t n = 0;
    while (n < cap) {
        std::uint8_t b = 0;
        if (HAL_UART_Receive(h, &b, 1u, 0u) != HAL_OK) {
            break;
        }
        dst[n++] = b;
    }
    return n;
#else
    (void)dst;
    (void)cap;
    return 0u;
#endif
}

extern "C" void malgrind_stm32_poll() noexcept {
    if (!g_initialized.load(std::memory_order_acquire)) return;
    const std::uint32_t now_ms = g_tick_ms.load(std::memory_order_relaxed);
    g_last_main_poll_ms.store(now_ms, std::memory_order_relaxed);
    g_has_main_poll.store(true, std::memory_order_release);
    if (!try_enter_poll()) return;
    tx_ring_drain_nonblocking();
    malgrind_cortexm_poll();
    tx_ring_drain_nonblocking();
    exit_poll();
}

extern "C" [[gnu::used]] void malgrind_stm32_on_systick(const ExceptionFrame* frame) noexcept {
#if defined(__arm__) || defined(__thumb__)
    // Keep malgrind_agent_marker live under --gc-sections.
    __asm__ volatile("" : : "r"(malgrind_agent_marker));
#else
    (void)malgrind_agent_marker;
#endif

    const std::uint32_t now_ms = tick_inc();
    const std::uint32_t cpu_hz = detect_cpu_hz();

    if (!g_initialized.load(std::memory_order_acquire)) {
        if (init_agent(cpu_hz)) {
            g_init_cpu_hz = cpu_hz;
            g_last_isr_poll_ms.store(now_ms, std::memory_order_relaxed);
            g_initialized.store(true, std::memory_order_release);
        }
        return;
    }

    maybe_patch_ram_vtor();

    // SystemClock_Config() often runs after HAL_Init() enables SysTick; update cpu_hz without clobbering state.
    if (cpu_hz != 0u && cpu_hz != g_init_cpu_hz && now_ms < kBootClockReinitWindowMs) {
        malgrind_cortexm_set_cpu_hz(cpu_hz);
        g_init_cpu_hz = cpu_hz;
    }

    malgrind_cortexm_sample_isr(0u, frame);

    // Drain any queued TX bytes non-blockingly on every tick.
    tx_ring_drain_nonblocking();

    // If user code calls malgrind_stm32_poll() from main/idle, keep polling out of SysTick ISR.
    if (g_has_main_poll.load(std::memory_order_acquire)) {
        const std::uint32_t since_main =
            static_cast<std::uint32_t>(now_ms - g_last_main_poll_ms.load(std::memory_order_relaxed));
        if (since_main < kMainPollLeaseMs) {
            return;
        }
    }

    const std::uint32_t last_poll = g_last_isr_poll_ms.load(std::memory_order_relaxed);
    if (static_cast<std::uint32_t>(now_ms - last_poll) >= kIsrPollGateMs) {
        if (try_enter_poll()) {
            g_last_isr_poll_ms.store(now_ms, std::memory_order_relaxed);
            malgrind_cortexm_poll();
            tx_ring_drain_nonblocking();
            exit_poll();
        }
    }
}

#if defined(__arm__) || defined(__thumb__)
// Thumb-1-compatible trampoline extracting MSP/PSP ExceptionFrame before any prologue modifies SP/LR,
// invoking malgrind_stm32_on_systick, then tail-chaining malgrind_stm32_next_systick (if RAM VTOR was
// patched) or __real_SysTick_Handler with original EXC_RETURN.
extern "C" [[gnu::naked, gnu::used]] void __wrap_SysTick_Handler() noexcept {
    __asm__ volatile(
        ".syntax unified\n"
        "mov r0, lr\n"
        "movs r1, #4\n"
        "tst r1, r0\n"
        "bne 1f\n"
        "mrs r0, msp\n"
        "b 2f\n"
        "1:\n"
        "mrs r0, psp\n"
        "2:\n"
        "push {r3, lr}\n"
        "bl malgrind_stm32_on_systick\n"
        "pop {r0, r1}\n"
        "mov lr, r1\n"
        "ldr r0, 3f\n"
        "ldr r0, [r0]\n"
        "cmp r0, #0\n"
        "bne 4f\n"
        "ldr r0, 5f\n"
        "4:\n"
        "bx r0\n"
        ".balign 4\n"
        "3:\n"
        ".word malgrind_stm32_next_systick\n"
        "5:\n"
        ".word __real_SysTick_Handler\n");
}

extern "C" [[gnu::naked, gnu::used]] void malgrind_stm32_noop_systick() noexcept {
    __asm__ volatile("bx lr");
}
#endif

#ifdef MALGRIND_MEMCHECK
struct _reent;
extern "C" {
void* __real__malloc_r(struct _reent* r, std::size_t size);
void* __real__calloc_r(struct _reent* r, std::size_t nmemb, std::size_t size);
void* __real__realloc_r(struct _reent* r, void* ptr, std::size_t size);
void __real__free_r(struct _reent* r, void* ptr);

void* __wrap__malloc_r(struct _reent* r, std::size_t size) {
    const std::uint32_t ret_pc =
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)));
    AllocHookGuard guard;
    void* p = __real__malloc_r(r, size);
    if (guard.active) {
        if (p != nullptr) {
            malgrind_cortexm_record_alloc(reinterpret_cast<std::uintptr_t>(p), size, ret_pc);
        } else if (size > 0u) {
            malgrind_cortexm_record_error(malgrind::kErrAllocFailed, static_cast<std::uint32_t>(size), ret_pc);
        }
        maybe_coop_poll();
    }
    return p;
}

void* __wrap__calloc_r(struct _reent* r, std::size_t nmemb, std::size_t size) {
    const std::uint32_t ret_pc =
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)));
    AllocHookGuard guard;
    void* p = __real__calloc_r(r, nmemb, size);
    if (guard.active) {
        const std::size_t total = nmemb * size;
        if (p != nullptr) {
            malgrind_cortexm_record_alloc(reinterpret_cast<std::uintptr_t>(p), total, ret_pc);
        } else if (total > 0u) {
            malgrind_cortexm_record_error(malgrind::kErrAllocFailed, static_cast<std::uint32_t>(total), ret_pc);
        }
        maybe_coop_poll();
    }
    return p;
}

void* __wrap__realloc_r(struct _reent* r, void* ptr, std::size_t size) {
    const std::uint32_t ret_pc =
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)));
    AllocHookGuard guard;
    void* p = __real__realloc_r(r, ptr, size);
    if (guard.active) {
        if (p != nullptr) {
            if (ptr != nullptr && ptr != p) {
                malgrind_cortexm_record_free(reinterpret_cast<std::uintptr_t>(ptr));
            }
            malgrind_cortexm_record_alloc(reinterpret_cast<std::uintptr_t>(p), size, ret_pc);
        } else if (size == 0u && ptr != nullptr) {
            malgrind_cortexm_record_free(reinterpret_cast<std::uintptr_t>(ptr));
        } else if (size > 0u) {
            malgrind_cortexm_record_error(malgrind::kErrAllocFailed, static_cast<std::uint32_t>(size), ret_pc);
        }
        maybe_coop_poll();
    }
    return p;
}

void __wrap__free_r(struct _reent* r, void* ptr) {
    AllocHookGuard guard;
    if (guard.active && ptr != nullptr) {
        malgrind_cortexm_record_free(reinterpret_cast<std::uintptr_t>(ptr));
    }
    __real__free_r(r, ptr);
}
}
#endif

// Referenced via `-Wl,-u,malgrind_stm32_autostart_link` to pull this object into the link.
extern "C" [[gnu::used]] void malgrind_stm32_autostart_link() {}
