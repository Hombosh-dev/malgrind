// Starts and drives the Cortex-M profiler agent on RP2040 without modifying user files.
//
// Hooks SysTick via both `-Wl,--wrap=isr_systick` and a `[[gnu::constructor]]` that:
//   1. Chains the RAM exception table via `exception_set_exclusive_handler(SYSTICK_EXCEPTION, ...)`
//      when `<hardware/exception.h>` is present (protecting against RAM-relocated vector tables where
//      `--wrap=isr_systick` alone is bypassed).
//   2. Enables SysTick at 1000 Hz if firmware/SDK leaves SysTick disabled at boot.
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
extern "C" [[gnu::weak]] extern std::uint32_t SystemCoreClock;
extern "C" [[gnu::weak]] extern char __end__;
extern "C" [[gnu::weak]] extern char __StackLimit;
extern "C" void __wrap_isr_systick() noexcept;
extern "C" void __real_isr_systick() noexcept;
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

#if defined(__arm__) || defined(__thumb__)
extern "C" [[gnu::used]] std::uint32_t malgrind_rp2040_next_systick = 0;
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

void tx_ring_drain_nonblocking() noexcept {
    const std::uint32_t primask = irq_save();
    if (g_tx_head == g_tx_tail) {
        irq_restore(primask);
        return;
    }
#if MALGRIND_RP2040_USE_HW_UART
    ensure_hw_uart_init();
    uart_inst_t* const u = selected_uart();
    for (unsigned burst = 0; burst < 32u && g_tx_head != g_tx_tail; ++burst) {
        if (!uart_is_writable(u)) break;
        const std::uint8_t b = g_tx_ring[g_tx_tail];
        g_tx_tail = static_cast<std::uint16_t>((g_tx_tail + 1u) & (kTxRingSize - 1u));
        uart_putc_raw(u, static_cast<char>(b));
    }
#elif defined(ARDUINO) && !defined(NO_SERIAL)
    if (Serial) {
        int avail = Serial.availableForWrite();
        while (avail > 0 && g_tx_head != g_tx_tail) {
            const std::uint8_t b = g_tx_ring[g_tx_tail];
            g_tx_tail = static_cast<std::uint16_t>((g_tx_tail + 1u) & (kTxRingSize - 1u));
            Serial.write(b);
            --avail;
        }
    }
#elif defined(PICO_ON_DEVICE) && __has_include("pico/stdio.h")
    // In Pico SDK USB-CDC mode, only drain outside ISR so TinyUSB never deadlocks in SysTick.
    if (!in_isr_context()) {
#if defined(LIB_PICO_STDIO_USB) && LIB_PICO_STDIO_USB && __has_include("pico/stdio_usb.h")
        if (!stdio_usb_connected()) {
            irq_restore(primask);
            return;
        }
#endif
        while (g_tx_head != g_tx_tail) {
            const std::uint8_t b = g_tx_ring[g_tx_tail];
            g_tx_tail = static_cast<std::uint16_t>((g_tx_tail + 1u) & (kTxRingSize - 1u));
            putchar_raw(static_cast<int>(b));
        }
    }
#endif
    irq_restore(primask);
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

void ensure_systick_enabled(std::uint32_t cpu_hz) noexcept {
#if defined(__arm__) || defined(__thumb__)
    volatile std::uint32_t& csr = *reinterpret_cast<volatile std::uint32_t*>(kSysTickCsrAddr);
    if ((csr & 1u) != 0u) return; // Already enabled by SDK/Arduino/RTOS.
    const std::uint32_t hz = cpu_hz != 0u ? cpu_hz : kDefaultRp2040CpuHz;
    std::uint32_t reload = (hz / 1000u);
    if (reload > 0u) --reload;
    if (reload > 0x00FFFFFFu) reload = 0x00FFFFFFu;
    *reinterpret_cast<volatile std::uint32_t*>(kSysTickRvrAddr) = reload;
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
    cfg.arch = malgrind::Arch::ArmV6M;
    cfg.tick_hz = 1000;
#if MALGRIND_RP2040_HAS_MALLINFO
    cfg.heap_stats = heap_stats_cb;
#endif
    return malgrind_cortexm_init(cfg);
}

#if defined(__arm__) || defined(__thumb__)
[[gnu::constructor, gnu::used]] void malgrind_rp2040_boot_hook() noexcept {
#if MALGRIND_RP2040_HAS_EXCEPTION_API
    const exception_handler_t prev = exception_get_vtable_handler(SYSTICK_EXCEPTION);
    const std::uint32_t prev_addr = reinterpret_cast<std::uintptr_t>(prev);
    const std::uint32_t wrap_addr = reinterpret_cast<std::uintptr_t>(&__wrap_isr_systick) | 1u;
    if (prev_addr != 0u && (prev_addr | 1u) != wrap_addr) {
        malgrind_rp2040_next_systick = prev_addr | 1u;
    }
    exception_set_exclusive_handler(SYSTICK_EXCEPTION, __wrap_isr_systick);
#endif
    ensure_systick_enabled(detect_cpu_hz());
}
#endif

} // namespace

extern "C" [[gnu::weak]] void malgrind_rp2040_write(const std::uint8_t* data, std::size_t len) {
    if (data == nullptr || len == 0u) return;
    if (in_isr_context()) {
        // Never block TinyUSB or UART inside SysTick ISR.
        tx_ring_drain_nonblocking();
        tx_ring_push(data, len);
        tx_ring_drain_nonblocking();
        return;
    }

    tx_ring_drain_nonblocking();
#if MALGRIND_RP2040_USE_HW_UART
    ensure_hw_uart_init();
    uart_inst_t* const u = selected_uart();
    for (std::size_t i = 0; i < len; ++i) {
        if (!uart_is_writable(u)) {
            tx_ring_push(data + i, len - i);
            break;
        }
        uart_putc_raw(u, static_cast<char>(data[i]));
    }
#elif defined(ARDUINO) && !defined(NO_SERIAL)
    if (!Serial) return;
    Serial.write(data, len);
#elif defined(PICO_ON_DEVICE)
#if defined(LIB_PICO_STDIO_USB) && LIB_PICO_STDIO_USB && __has_include("pico/stdio_usb.h")
    if (!stdio_usb_connected()) return;
#endif
#if __has_include("pico/stdio.h")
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

extern "C" [[gnu::used]] void malgrind_rp2040_on_systick(const ExceptionFrame* frame) noexcept {
#if defined(__arm__) || defined(__thumb__)
    // Keep malgrind_agent_marker live under --gc-sections.
    __asm__ volatile("" : : "r"(malgrind_agent_marker));
#else
    (void)malgrind_agent_marker;
#endif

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
#endif

// Referenced via `-Wl,-u,malgrind_rp2040_autostart_link` to pull this object into the link.
extern "C" [[gnu::used]] void malgrind_rp2040_autostart_link() {}
