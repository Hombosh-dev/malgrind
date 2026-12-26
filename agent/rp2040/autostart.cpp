// Starts and drives the Cortex-M profiler agent on RP2040 without modifying user files.
//
// Hooks SysTick through a `[[gnu::constructor]]` that installs the trampoline in the (RAM) vector table via the shared
// malgrind_cortexm_install_systick_hook() (`--wrap=isr_systick` alone is bypassed: the vector table and the weak default
// handler live in one object), and `--wrap=exception_set_exclusive_handler`, which stops arduino-pico's main()/main1()
// from hard-asserting on the already-hooked slot. Every tick re-asserts the 1000 Hz reload on its own core, because
// arduino-pico's RP2040::begin() reprograms SysTick after the constructor, once per core.
// Profiler initialization runs lazily on the first SysTick interrupt after clocks/USB are ready.
#include "malgrind/platform/cortexm.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

#if (defined(__arm__) || defined(__thumb__)) && __has_include(<malloc.h>)
#include <malloc.h>
#define MALGRIND_RP2040_HAS_MALLINFO 1
#else
#define MALGRIND_RP2040_HAS_MALLINFO 0
#endif

#if defined(ARDUINO)
#include <Arduino.h>
#elif defined(PICO_ON_DEVICE)
#if __has_include("pico/stdlib.h")
#include "pico/stdlib.h"
#endif
#if __has_include("pico/stdio.h")
#include "pico/stdio.h"
#endif
#if defined(LIB_PICO_STDIO_USB) && LIB_PICO_STDIO_USB && __has_include("pico/stdio_usb.h")
#include "pico/stdio_usb.h"
#endif
#endif

#if (defined(ARDUINO) || defined(PICO_ON_DEVICE)) && __has_include("hardware/clocks.h")
#include "hardware/clocks.h"
#endif

#if (defined(ARDUINO) || defined(PICO_ON_DEVICE)) && __has_include("hardware/exception.h")
#include "hardware/exception.h"
#define MALGRIND_RP2040_HAS_EXCEPTION_API 1
#else
#define MALGRIND_RP2040_HAS_EXCEPTION_API 0
#endif

#if defined(MALGRIND_RP2040_UART_NUM) && (defined(ARDUINO) || defined(PICO_ON_DEVICE)) && \
    __has_include("hardware/uart.h") && __has_include("hardware/gpio.h")
#include "hardware/gpio.h"
#include "hardware/uart.h"
#define MALGRIND_RP2040_USE_HW_UART 1
#else
#define MALGRIND_RP2040_USE_HW_UART 0
#endif

#ifndef MALGRIND_RATE_HZ
#define MALGRIND_RATE_HZ 997
#endif

#ifndef MALGRIND_START_SAMPLING
#define MALGRIND_START_SAMPLING 1
#endif

#ifndef MALGRIND_RP2040_UART_BAUD
#define MALGRIND_RP2040_UART_BAUD 115200
#endif

// Marker searched by the host (kRp2040AgentMarkerV2) so flash backup skips images that already hold the agent.
extern "C" [[gnu::used]] const char malgrind_agent_marker[] = "malgrind-agent-v2";

// Weak hooks allowing firmware/board code to customize USB-CDC/UART transport, clock/timebase, or polling.
extern "C" {
[[gnu::weak]] void malgrind_rp2040_write(const std::uint8_t* data, std::size_t len);
[[gnu::weak]] std::size_t malgrind_rp2040_read(std::uint8_t* dst, std::size_t cap);
[[gnu::weak]] std::uint32_t malgrind_rp2040_cpu_hz();
[[gnu::weak]] std::uint32_t malgrind_rp2040_millis();
void malgrind_rp2040_poll() noexcept;
}

#if defined(__arm__) || defined(__thumb__)
extern "C" {
[[gnu::weak]] extern std::uint32_t SystemCoreClock;
[[gnu::weak]] extern char __end__;
[[gnu::weak]] extern char __StackLimit;
#ifdef MALGRIND_MEMCHECK
[[gnu::weak]] extern char __data_start__;
[[gnu::weak]] extern char __bss_end__;
[[gnu::weak]] extern char __StackTop;
[[gnu::weak]] extern char __StackOneBottom;
[[gnu::weak]] extern char __StackOneTop;
#endif
void __wrap_isr_systick() noexcept;
void __real_isr_systick() noexcept;
void malgrind_rp2040_noop_systick() noexcept;
void __wrap_exception_set_exclusive_handler(int num, void (*handler)()) noexcept;
void __real_exception_set_exclusive_handler(int num, void (*handler)()) noexcept;
}
#endif

namespace {

constexpr std::uint32_t kIsrPollGateMs = 50;
constexpr std::uint32_t kMainPollLeaseMs = 500;
constexpr std::uint32_t kBootClockReinitWindowMs = 500;
constexpr std::uint32_t kDefaultRp2040CpuHz = 125'000'000u;
constexpr std::uint32_t kRp2040TimerRawlAddr = 0x40054028u;
constexpr std::uint32_t kRp2040SioCpuidAddr = 0xD0000000u;
constexpr std::uint32_t kSysTickCsrAddr = 0xE000E010u;
constexpr std::uint32_t kSysTickRvrAddr = 0xE000E014u;
constexpr std::uint32_t kSysTickCvrAddr = 0xE000E018u;
constexpr std::size_t kTxRingSize = 2048; // power of two

constexpr std::uint16_t kInitRateHz =
    (MALGRIND_RATE_HZ) != 0 ? static_cast<std::uint16_t>(MALGRIND_RATE_HZ) : static_cast<std::uint16_t>(997);
constexpr bool kStartSampling = (MALGRIND_START_SAMPLING) != 0;

std::atomic<std::uint32_t> g_tick_ms{0};
std::atomic<std::uint32_t> g_last_isr_poll_ms{0};
std::atomic<std::uint32_t> g_last_main_poll_ms{0};
std::atomic<bool> g_has_main_poll{false};
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_in_poll{false};
std::uint32_t g_init_cpu_hz = 0;

// Non-blocking 2 KiB TX ring buffer so TinyUSB / UART never blocks inside SysTick ISR.
std::uint8_t g_tx_ring[kTxRingSize]{};
std::uint16_t g_tx_head = 0;
std::uint16_t g_tx_tail = 0;
bool g_tx_draining = false;

#if defined(__arm__) || defined(__thumb__)
extern "C" {
[[gnu::used]] std::uint32_t malgrind_rp2040_next_systick = 0;
}
#endif

#if MALGRIND_RP2040_USE_HW_UART
bool g_hw_uart_ready = false;

inline uart_inst_t* selected_uart() noexcept {
#if MALGRIND_RP2040_UART_NUM == 1
    return uart1;
#else
    return uart0;
#endif
}

void ensure_hw_uart_init() noexcept {
    if (g_hw_uart_ready) return;
    uart_inst_t* const u = selected_uart();
    constexpr unsigned kBaud =
        (MALGRIND_RP2040_UART_BAUD) > 0 ? static_cast<unsigned>(MALGRIND_RP2040_UART_BAUD) : 115200u;
    uart_init(u, kBaud);
#if defined(MALGRIND_RP2040_UART_TX_PIN)
    constexpr unsigned kTxPin = static_cast<unsigned>(MALGRIND_RP2040_UART_TX_PIN);
#elif MALGRIND_RP2040_UART_NUM == 1
    constexpr unsigned kTxPin = 4u;
#else
    constexpr unsigned kTxPin = 0u;
#endif
#if defined(MALGRIND_RP2040_UART_RX_PIN)
    constexpr unsigned kRxPin = static_cast<unsigned>(MALGRIND_RP2040_UART_RX_PIN);
#elif MALGRIND_RP2040_UART_NUM == 1
    constexpr unsigned kRxPin = 5u;
#else
    constexpr unsigned kRxPin = 1u;
#endif
    gpio_set_function(kTxPin, GPIO_FUNC_UART);
    gpio_set_function(kRxPin, GPIO_FUNC_UART);
    g_hw_uart_ready = true;
}
#endif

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

bool try_enter_poll() noexcept {
#if defined(__arm__) || defined(__thumb__)
    // ARMv6-M lacks LDREX/STREX; mask interrupts briefly instead of emitting libatomic RMW calls.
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

void exit_poll() noexcept {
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

std::uint32_t current_core_id() noexcept {
#if defined(__arm__) || defined(__thumb__)
    return *reinterpret_cast<const volatile std::uint32_t*>(kRp2040SioCpuidAddr) & 1u;
#else
    return 0u;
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

#if MALGRIND_RP2040_USE_HW_UART
std::size_t tx_ring_push_front(const std::uint8_t* data, std::size_t len) noexcept {
    const std::uint32_t primask = irq_save();
    const std::size_t used = static_cast<std::size_t>((g_tx_head - g_tx_tail) & (kTxRingSize - 1u));
    const std::size_t avail = (kTxRingSize - 1u) - used;
    const std::size_t take = len < avail ? len : avail;
    for (std::size_t i = take; i > 0u; --i) {
        g_tx_tail = static_cast<std::uint16_t>((g_tx_tail - 1u) & (kTxRingSize - 1u));
        g_tx_ring[g_tx_tail] = data[i - 1u];
    }
    irq_restore(primask);
    return take;
}
#endif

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

void tx_ring_drain_nonblocking() noexcept {
    TxDrainGuard guard;
    if (!guard.active || tx_ring_empty()) return;
#if MALGRIND_RP2040_USE_HW_UART
    ensure_hw_uart_init();
    uart_inst_t* const u = selected_uart();
    for (unsigned burst = 0; burst < 32u; ++burst) {
        if (!uart_is_writable(u)) break;
        std::uint8_t b = 0;
        if (tx_ring_peek(&b, 1u) == 0u) break;
        tx_ring_consume(1u);
        uart_putc_raw(u, static_cast<char>(b));
    }
#elif defined(ARDUINO) && !defined(NO_SERIAL)
    if (Serial) {
        const int avail = Serial.availableForWrite();
        if (avail > 0) {
            std::uint8_t batch[64]{};
            const std::size_t want = static_cast<std::size_t>(avail) < sizeof(batch) ? static_cast<std::size_t>(avail)
                                                                                     : sizeof(batch);
            const std::size_t n = tx_ring_peek(batch, want);
            if (n > 0u) {
                const std::size_t written = Serial.write(batch, n);
                tx_ring_consume(written);
            }
        }
    }
#elif defined(PICO_ON_DEVICE) && __has_include("pico/stdio.h")
    // In Pico SDK USB-CDC mode, only drain outside ISR so TinyUSB never deadlocks in SysTick.
    if (!in_isr_context()) {
#if defined(LIB_PICO_STDIO_USB) && LIB_PICO_STDIO_USB && __has_include("pico/stdio_usb.h")
        if (!stdio_usb_connected()) return;
#endif
        std::uint8_t batch[64]{};
        for (std::size_t drained = 0; drained < kTxRingSize;) {
            const std::size_t n = tx_ring_peek(batch, sizeof(batch));
            if (n == 0u) break;
            for (std::size_t i = 0; i < n; ++i) {
                putchar_raw(static_cast<int>(batch[i]));
            }
            tx_ring_consume(n);
            drained += n;
        }
    }
#endif
}

std::size_t heap_stats_cb(void*, malgrind::HeapRegion* out, std::size_t max_n) noexcept {
#if MALGRIND_RP2040_HAS_MALLINFO
    if (out == nullptr || max_n == 0u) return 0u;
    const struct mallinfo mi = mallinfo();
    const std::uint32_t used = mi.uordblks > 0 ? static_cast<std::uint32_t>(mi.uordblks) : 0u;
    const std::uint32_t free_in_arena = mi.fordblks > 0 ? static_cast<std::uint32_t>(mi.fordblks) : 0u;
    std::uint32_t total = mi.arena > 0 ? static_cast<std::uint32_t>(mi.arena) : (used + free_in_arena);
#if defined(__arm__) || defined(__thumb__)
    if (&__end__ != nullptr && &__StackLimit != nullptr && &__StackLimit > &__end__) {
        const std::uintptr_t span = static_cast<std::uintptr_t>(&__StackLimit - &__end__);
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
    if (malgrind_rp2040_write != nullptr) {
        malgrind_rp2040_write(data, len);
    }
}

std::size_t read_cb(void*, std::uint8_t* dst, std::size_t cap) {
    if (malgrind_rp2040_read != nullptr) {
        return malgrind_rp2040_read(dst, cap);
    }
    return 0;
}

std::uint32_t cycle_counter_cb(void*) {
#if defined(__arm__) || defined(__thumb__)
    // RP2040 TIMER->TIMERAWL (1 us free-running hardware timer, no latch side effects).
    return *reinterpret_cast<const volatile std::uint32_t*>(kRp2040TimerRawlAddr);
#else
    return 0u;
#endif
}

std::uint32_t millis_cb(void*) {
    if (malgrind_rp2040_millis != nullptr) {
        return malgrind_rp2040_millis();
    }
    return g_tick_ms.load(std::memory_order_relaxed);
}

std::uint32_t detect_cpu_hz() noexcept {
    if (malgrind_rp2040_cpu_hz != nullptr) {
        const std::uint32_t custom = malgrind_rp2040_cpu_hz();
        if (custom != 0u) return custom;
    }
#if (defined(ARDUINO) || defined(PICO_ON_DEVICE)) && __has_include("hardware/clocks.h")
    const std::uint32_t sys_hz = clock_get_hz(clk_sys);
    if (sys_hz != 0u) return sys_hz;
#endif
#if defined(__arm__) || defined(__thumb__)
    if (&SystemCoreClock != nullptr && SystemCoreClock != 0u) {
        return SystemCoreClock;
    }
#endif
#ifdef F_CPU
    return static_cast<std::uint32_t>(F_CPU);
#else
    return kDefaultRp2040CpuHz;
#endif
}

// 1 kHz SysTick reload for `cpu_hz`.
std::uint32_t systick_reload_for(std::uint32_t cpu_hz) noexcept {
    const std::uint32_t hz = cpu_hz != 0u ? cpu_hz : kDefaultRp2040CpuHz;
    std::uint32_t reload = (hz / 1000u);
    if (reload > 0u) --reload;
    if (reload > 0x00FFFFFFu) reload = 0x00FFFFFFu;
    return reload;
}

// arduino-pico's RP2040::begin() runs from main()/main1() (after our constructor, once per core) and reprograms
// SysTick to a 24-bit free-running count. SysTick is per core, so every tick takes the 1 kHz reload back.
// ponytail: rp2040.getCycleCount*() reads that count and is wrong while the agent runs; micros()/millis() use TIMER.
void reassert_systick_rate(std::uint32_t cpu_hz) noexcept {
#if defined(__arm__) || defined(__thumb__)
    volatile std::uint32_t& rvr = *reinterpret_cast<volatile std::uint32_t*>(kSysTickRvrAddr);
    const std::uint32_t reload = systick_reload_for(cpu_hz);
    if (rvr == reload) return;
    rvr = reload;
    *reinterpret_cast<volatile std::uint32_t*>(kSysTickCvrAddr) = 0u;
#else
    (void)cpu_hz;
#endif
}

void ensure_systick_enabled(std::uint32_t cpu_hz) noexcept {
#if defined(__arm__) || defined(__thumb__)
    volatile std::uint32_t& csr = *reinterpret_cast<volatile std::uint32_t*>(kSysTickCsrAddr);
    if ((csr & 1u) != 0u) return; // Already enabled by SDK/Arduino/RTOS.
    *reinterpret_cast<volatile std::uint32_t*>(kSysTickRvrAddr) = systick_reload_for(cpu_hz);
    *reinterpret_cast<volatile std::uint32_t*>(kSysTickCvrAddr) = 0u;
    csr = 0x7u; // CLKSOURCE | TICKINT | ENABLE
#else
    (void)cpu_hz;
#endif
}

bool init_agent(std::uint32_t cpu_hz) noexcept {
    CortexMConfig cfg{};
    cfg.target_name = "rp2040";
    cfg.cpu_hz = cpu_hz;
    cfg.rate_hz = kInitRateHz;
    cfg.start_sampling = kStartSampling;
    cfg.num_cores = malgrind::kMaxCores >= 2u ? 2u : 1u;
    // Cortex-M0+ has no DWT CYCCNT; platforms/cortexm scales 1 us TIMERAWL deltas using cpu_hz.
    cfg.has_dwt_cyccnt = false;
    cfg.ctx = nullptr;
    cfg.write_bytes = write_cb;
    cfg.read_bytes = read_cb;
    cfg.cycle_counter = cycle_counter_cb;
    cfg.millis = millis_cb;
    cfg.on_state_change = nullptr;
    cfg.settle = [](void*) noexcept {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const std::uint32_t t0_us = cycle_counter_cb(nullptr);
        constexpr std::uint32_t kSettleTimeoutUs = 500u;
        constexpr std::uint32_t kMaxSpins = 8192u;
        for (std::uint32_t spin = 0; spin < kMaxSpins; ++spin) {
            if (!malgrind_cortexm_in_isr(0u) && !malgrind_cortexm_in_isr(1u)) return;
            if (static_cast<std::uint32_t>(cycle_counter_cb(nullptr) - t0_us) >= kSettleTimeoutUs) {
                return;
            }
        }
    };
    cfg.arch = malgrind::Arch::ArmV6M;
    cfg.tick_hz = 1000;
#if MALGRIND_RP2040_HAS_MALLINFO
    cfg.heap_stats = heap_stats_cb;
#endif
#ifdef MALGRIND_MEMCHECK
    // RP2040 SIO hardware spinlock #31 (0xD000017C) + PRIMASK protects both cores and ISRs.
    cfg.lock = [](void*) noexcept -> std::uint32_t {
        const std::uint32_t primask = irq_save();
#if defined(__arm__) || defined(__thumb__)
        volatile std::uint32_t* const spinlock = reinterpret_cast<volatile std::uint32_t*>(0xD000017Cu);
        while (*spinlock == 0u) {
        }
        __asm__ volatile("dmb" ::: "memory");
#endif
        return primask;
    };
    cfg.unlock = [](void*, std::uint32_t tok) noexcept {
#if defined(__arm__) || defined(__thumb__)
        __asm__ volatile("dmb" ::: "memory");
        *reinterpret_cast<volatile std::uint32_t*>(0xD000017Cu) = 1u;
#endif
        irq_restore(tok);
    };
    cfg.in_isr = [](void*) noexcept -> bool { return in_isr_context(); };
    cfg.time_us = cycle_counter_cb;
    cfg.collect_roots = [](void*, malgrind::ScanRange* out, std::size_t max_n) noexcept -> std::size_t {
        std::size_t n = 0;
        std::uintptr_t mc_b = 0, mc_e = 0;
        malgrind_cortexm_scratch_span(&mc_b, &mc_e);
        const std::uintptr_t tx_b = reinterpret_cast<std::uintptr_t>(g_tx_ring);
        const std::uintptr_t tx_e = tx_b + sizeof(g_tx_ring);

        auto add_excluding = [&](std::uintptr_t b, std::uintptr_t e) noexcept {
            if (e <= b || n >= max_n) return;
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
        if (&__data_start__ != nullptr && &__bss_end__ != nullptr && &__bss_end__ > &__data_start__) {
            add_excluding(reinterpret_cast<std::uintptr_t>(&__data_start__),
                          reinterpret_cast<std::uintptr_t>(&__bss_end__));
        }
        if (&__StackTop != nullptr) {
            volatile std::uintptr_t sp_probe = 0;
            const std::uintptr_t sp = reinterpret_cast<std::uintptr_t>(&sp_probe);
            const std::uintptr_t top = reinterpret_cast<std::uintptr_t>(&__StackTop);
            if (top > sp && n < max_n) out[n++] = {sp, top};
        }
        const std::uintptr_t s1_bot = reinterpret_cast<std::uintptr_t>(&__StackOneBottom);
        const std::uintptr_t s1_top = reinterpret_cast<std::uintptr_t>(&__StackOneTop);
        if (s1_bot != 0u && s1_top > s1_bot && n < max_n) {
            out[n++] = {s1_bot, s1_top};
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
int g_alloc_hook_depth[2]{};

struct AllocHookGuard {
    std::uint32_t core;
    bool active;
    AllocHookGuard() noexcept : core(current_core_id() & 1u) {
        const std::uint32_t primask = irq_save();
        active = (g_alloc_hook_depth[core]++ == 0);
        irq_restore(primask);
    }
    ~AllocHookGuard() noexcept {
        const std::uint32_t primask = irq_save();
        --g_alloc_hook_depth[core];
        irq_restore(primask);
    }
};

void maybe_coop_poll() noexcept {
    if (in_isr_context() || current_core_id() != 0u || !g_initialized.load(std::memory_order_acquire)) return;
    const std::uint32_t now_ms = g_tick_ms.load(std::memory_order_relaxed);
    const std::uint32_t last_main = g_last_main_poll_ms.load(std::memory_order_relaxed);
    if (!g_has_main_poll.load(std::memory_order_acquire) ||
        static_cast<std::uint32_t>(now_ms - last_main) >= kIsrPollGateMs) {
        malgrind_rp2040_poll();
    }
}
#endif

#if defined(__arm__) || defined(__thumb__)
[[gnu::constructor, gnu::used]] void malgrind_rp2040_boot_hook() noexcept {
    // Not exception_set_exclusive_handler(): its hard_assert compares against `isr_systick` as seen by the SDK,
    // which --wrap redirects to __wrap_isr_systick, so the check fails, the SDK panics (`bkpt`) and the core
    // locks up before USB enumerates. The shared hook patches the SDK's RAM vector table directly, and chains to
    // a plain return instead of the SDK's default `bkpt #0` isr_systick.
    (void)malgrind_cortexm_install_systick_hook(
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&__wrap_isr_systick)),
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&malgrind_rp2040_noop_systick)),
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&__real_isr_systick)),
        &malgrind_rp2040_next_systick);
    ensure_systick_enabled(detect_cpu_hz());
}
#endif

} // namespace

extern "C" [[gnu::weak]] void malgrind_rp2040_write(const std::uint8_t* data, std::size_t len) {
    if (data == nullptr || len == 0u || current_core_id() != 0u) return;
    if (in_isr_context()) {
        // Never block TinyUSB or UART inside SysTick ISR.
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
#if MALGRIND_RP2040_USE_HW_UART
    ensure_hw_uart_init();
    uart_inst_t* const u = selected_uart();
    for (std::size_t drained = 0; drained < kTxRingSize; ++drained) {
        if (!uart_is_writable(u)) break;
        std::uint8_t b = 0;
        if (tx_ring_peek(&b, 1u) == 0u) break;
        tx_ring_consume(1u);
        uart_putc_raw(u, static_cast<char>(b));
    }
    if (!tx_ring_empty()) {
        tx_ring_push(data, len);
        return;
    }
    for (std::size_t i = 0; i < len; ++i) {
        if (!uart_is_writable(u)) {
            tx_ring_push_front(data + i, len - i); // keep remainder ahead of any ISR frame queued mid-loop
            break;
        }
        uart_putc_raw(u, static_cast<char>(data[i]));
    }
#elif defined(ARDUINO) && !defined(NO_SERIAL)
    if (!Serial) return;
    std::uint8_t batch[64]{};
    for (std::size_t drained = 0; drained < kTxRingSize;) {
        const std::size_t n = tx_ring_peek(batch, sizeof(batch));
        if (n == 0u) break;
        const std::size_t written = Serial.write(batch, n);
        tx_ring_consume(written);
        if (written == 0u) break;
        drained += written;
    }
    if (!tx_ring_empty()) {
        tx_ring_push(data, len);
        return;
    }
    Serial.write(data, len);
#elif defined(PICO_ON_DEVICE)
#if defined(LIB_PICO_STDIO_USB) && LIB_PICO_STDIO_USB && __has_include("pico/stdio_usb.h")
    if (!stdio_usb_connected()) return;
#endif
#if __has_include("pico/stdio.h")
    std::uint8_t batch[64]{};
    for (std::size_t drained = 0; drained < kTxRingSize;) {
        const std::size_t n = tx_ring_peek(batch, sizeof(batch));
        if (n == 0u) break;
        for (std::size_t i = 0; i < n; ++i) {
            putchar_raw(static_cast<int>(batch[i]));
        }
        tx_ring_consume(n);
        drained += n;
    }
    if (!tx_ring_empty()) {
        tx_ring_push(data, len);
        return;
    }
    for (std::size_t i = 0; i < len; ++i) {
        putchar_raw(static_cast<int>(data[i]));
    }
#else
    (void)data;
    (void)len;
#endif
#else
    (void)data;
    (void)len;
#endif
}

extern "C" [[gnu::weak]] std::size_t malgrind_rp2040_read(std::uint8_t* dst, std::size_t cap) {
    if (dst == nullptr || cap == 0u) return 0u;
#if MALGRIND_RP2040_USE_HW_UART
    ensure_hw_uart_init();
    uart_inst_t* const u = selected_uart();
    std::size_t n = 0;
    while (n < cap && uart_is_readable(u)) {
        dst[n++] = static_cast<std::uint8_t>(uart_getc(u));
    }
    return n;
#elif defined(ARDUINO) && !defined(NO_SERIAL)
    if (!Serial) return 0u;
    std::size_t n = 0;
    while (n < cap && Serial.available() > 0) {
        const int ch = Serial.read();
        if (ch < 0) break;
        dst[n++] = static_cast<std::uint8_t>(ch);
    }
    return n;
#elif defined(PICO_ON_DEVICE) && __has_include("pico/stdio.h")
    if (in_isr_context()) return 0u;
#if defined(LIB_PICO_STDIO_USB) && LIB_PICO_STDIO_USB && __has_include("pico/stdio_usb.h")
    if (!stdio_usb_connected()) return 0u;
#endif
    std::size_t n = 0;
    while (n < cap) {
        const int ch = getchar_timeout_us(0u);
        if (ch < 0) break;
        dst[n++] = static_cast<std::uint8_t>(ch);
    }
    return n;
#else
    (void)dst;
    (void)cap;
    return 0u;
#endif
}

extern "C" void malgrind_rp2040_poll() noexcept {
    if (current_core_id() != 0u || !g_initialized.load(std::memory_order_acquire)) return;
    const std::uint32_t now_ms = g_tick_ms.load(std::memory_order_relaxed);
    g_last_main_poll_ms.store(now_ms, std::memory_order_relaxed);
    g_has_main_poll.store(true, std::memory_order_release);
    if (!try_enter_poll()) return;
    tx_ring_drain_nonblocking();
    malgrind_cortexm_poll();
    tx_ring_drain_nonblocking();
    exit_poll();
}

extern "C" [[gnu::used]] void malgrind_rp2040_on_systick(const ExceptionFrame* frame) noexcept {
#if defined(__arm__) || defined(__thumb__)
    // Keep malgrind_agent_marker live under --gc-sections.
    __asm__ volatile("" : : "r"(malgrind_agent_marker));
#else
    (void)malgrind_agent_marker;
#endif

    reassert_systick_rate(detect_cpu_hz());
    const std::uint32_t core = current_core_id();
    if (core != 0u) {
        if (g_initialized.load(std::memory_order_acquire)) {
            malgrind_cortexm_sample_isr(static_cast<std::uint8_t>(core), frame);
        }
        return;
    }

    const std::uint32_t now_ms = g_tick_ms.load(std::memory_order_relaxed) + 1u;
    g_tick_ms.store(now_ms, std::memory_order_relaxed);
    const std::uint32_t cpu_hz = detect_cpu_hz();

    if (!g_initialized.load(std::memory_order_acquire)) {
        if (init_agent(cpu_hz)) {
            g_init_cpu_hz = cpu_hz;
            g_last_isr_poll_ms.store(now_ms, std::memory_order_relaxed);
            g_initialized.store(true, std::memory_order_release);
        }
        return;
    }

    // Update cpu_hz if PLL / system clock initialization finishes after early SysTick startup,
    // without clobbering sampling state, rate, or pending samples.
    if (cpu_hz != 0u && cpu_hz != g_init_cpu_hz && now_ms < kBootClockReinitWindowMs) {
        malgrind_cortexm_set_cpu_hz(cpu_hz);
        g_init_cpu_hz = cpu_hz;
    }

    malgrind_cortexm_sample_isr(0u, frame);

    // Drain any queued TX bytes non-blockingly on every tick.
    tx_ring_drain_nonblocking();

    // If user code calls malgrind_rp2040_poll() from main/loop, keep USB-CDC/UART polling out of SysTick ISR.
    if (g_has_main_poll.load(std::memory_order_acquire)) {
        const std::uint32_t since_main =
            static_cast<std::uint32_t>(now_ms - g_last_main_poll_ms.load(std::memory_order_relaxed));
        if (since_main < kMainPollLeaseMs) {
            return;
        }
    }

    const std::uint32_t last_poll = g_last_isr_poll_ms.load(std::memory_order_relaxed);
    if (static_cast<std::uint32_t>(now_ms - last_poll) >= kIsrPollGateMs && try_enter_poll()) {
        g_last_isr_poll_ms.store(now_ms, std::memory_order_relaxed);
        malgrind_cortexm_poll();
        tx_ring_drain_nonblocking();
        exit_poll();
    }
}

#if defined(__arm__) || defined(__thumb__)
// ARMv6-M Thumb-1-compatible trampoline extracting MSP/PSP ExceptionFrame before any prologue modifies
// SP/LR, invoking malgrind_rp2040_on_systick, then tail-chaining malgrind_rp2040_next_systick (when
// installed via exception_set_exclusive_handler) or __real_isr_systick with original EXC_RETURN.
extern "C" [[gnu::naked, gnu::used]] void __wrap_isr_systick() noexcept {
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
        "bl malgrind_rp2040_on_systick\n"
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
        ".word malgrind_rp2040_next_systick\n"
        "5:\n"
        ".word __real_isr_systick\n");
}

extern "C" [[gnu::naked, gnu::used]] void malgrind_rp2040_noop_systick() noexcept {
    __asm__ volatile("bx lr");
}

// arduino-pico's main()/main1() call exception_set_exclusive_handler(SYSTICK_EXCEPTION, ...) after our constructor
// has put the agent in that slot; the SDK hard-asserts (panic -> bkpt -> HardFault) on a non-default handler.
// Keep the agent in the slot and drop that one call (its handler only maintains the cycle-counter epoch).
extern "C" [[gnu::used]] void __wrap_exception_set_exclusive_handler(int num, void (*handler)()) noexcept {
    constexpr int kSysTickException = 15;
    if (num == kSysTickException) return;
    __real_exception_set_exclusive_handler(num, handler);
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

// Referenced via `-Wl,-u,malgrind_rp2040_autostart_link` to pull this object into the link.
extern "C" [[gnu::used]] void malgrind_rp2040_autostart_link() {}
