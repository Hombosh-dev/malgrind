#include "malgrind/platform/esp32.hpp"

#include "malgrind/command.hpp"
#include "malgrind/profiler.hpp"

#include "driver/gptimer.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_cpu.h"
#include "esp_cpu_utils.h"
#include "esp_debug_helpers.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#if defined(CONFIG_MALGRIND_TRANSPORT_USB_SERIAL_JTAG) && CONFIG_MALGRIND_TRANSPORT_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif

#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
#include "malgrind/events.hpp"
#include "malgrind/leakscan.hpp"
#include "freertos/portmacro.h"
#endif

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>

#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
extern "C" char _data_start, _data_end, _bss_start, _bss_end; // linker symbols: the static RAM that roots the leak scan
#if defined(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY) && CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
extern "C" char _ext_ram_bss_start, _ext_ram_bss_end;
#endif
#if defined(CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY) && CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY
extern "C" char _ext_ram_noinit_start, _ext_ram_noinit_end;
#endif
#endif

namespace {

using namespace malgrind;

constexpr const char* kTag = "malgrind";
constexpr std::uint32_t kFlushMs = 250;
constexpr std::uint32_t kStatsMs = 1000;
constexpr std::uint32_t kHelloMs = 1000;
constexpr std::uint32_t kScanMs = 5000;  // leak scan period (memcheck builds)
constexpr std::uint32_t kScanGapMs = 100; // between the two scans of a requested one
constexpr std::uint32_t kPollMs = 50;
constexpr std::uint16_t kAgentVersion = 2;
constexpr std::uint16_t kMinRateHz = 10;
constexpr std::uint16_t kMaxRateHz = 5000;
constexpr std::uint16_t kDefaultRateHz = 997;
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
constexpr std::uint32_t kSupportedCaps = kCapSamples | kCapHeap | kCapTasks | kCapAllocs | kCapErrors;
#else
constexpr std::uint32_t kSupportedCaps = kCapSamples | kCapHeap | kCapTasks;
#endif
constexpr std::size_t kMaxRawTasks = 64;
constexpr std::size_t kMaxEncodedTasks = 32;

struct PrevTaskRuntime {
    TaskHandle_t handle = nullptr;
    std::uint32_t runtime = 0;
};

// File-scope task stats buffers so run_leak_scan can exclude them from .bss roots.
TaskStatus_t g_task_raw[kMaxRawTasks]{};
PrevTaskRuntime g_task_prev[kMaxRawTasks]{};

// ---- Telemetry transport -------------------------------------------------------------------------
// Frames, HELLO beacons and commands travel over one byte stream picked at build time (Kconfig choice
// MALGRIND_TRANSPORT): a UART (number, baud and pins configurable) or the built-in USB-Serial-JTAG.
#if defined(CONFIG_MALGRIND_TRANSPORT_USB_SERIAL_JTAG) && CONFIG_MALGRIND_TRANSPORT_USB_SERIAL_JTAG
#if !defined(SOC_USB_SERIAL_JTAG_SUPPORTED) || !SOC_USB_SERIAL_JTAG_SUPPORTED
#error "CONFIG_MALGRIND_TRANSPORT_USB_SERIAL_JTAG: this chip has no USB-Serial-JTAG peripheral"
#endif

constexpr TickType_t kUsjWriteTimeout = pdMS_TO_TICKS(20) > 0 ? pdMS_TO_TICKS(20) : 1;

bool transport_init() {
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t cfg{};
        cfg.tx_buffer_size = 4096;
        cfg.rx_buffer_size = 256;
        if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
            ESP_LOGE(kTag, "USB-Serial-JTAG driver install failed");
            return false;
        }
    }
#if defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    // Console + frames share the port through the interrupt-driven driver; plain stdout would busy-wait.
    usb_serial_jtag_vfs_use_driver();
#endif
    return true;
}

// Never blocks for long: with no host reading, the frame is dropped instead of stalling the agent.
void transport_write(const std::uint8_t* src, std::size_t n) {
    if (!usb_serial_jtag_is_connected()) return;
    while (n > 0) {
        const int w = usb_serial_jtag_write_bytes(src, n, kUsjWriteTimeout);
        if (w <= 0) return; // abort the rest of this frame; the host resynchronises on the next magic
        const std::size_t sent = static_cast<std::size_t>(w) < n ? static_cast<std::size_t>(w) : n;
        src += sent;
        n -= sent;
    }
}

int transport_read(std::uint8_t* dst, std::size_t cap) {
    const int n = usb_serial_jtag_read_bytes(dst, static_cast<std::uint32_t>(cap), 0);
    return n > 0 ? n : 0;
}

#else // UART transport (default)

#ifndef CONFIG_MALGRIND_UART_NUM
#define CONFIG_MALGRIND_UART_NUM 0
#endif
#ifndef CONFIG_MALGRIND_UART_BAUD
#define CONFIG_MALGRIND_UART_BAUD 921600
#endif
#ifndef CONFIG_MALGRIND_UART_TX_GPIO
#define CONFIG_MALGRIND_UART_TX_GPIO -1
#endif
#ifndef CONFIG_MALGRIND_UART_RX_GPIO
#define CONFIG_MALGRIND_UART_RX_GPIO -1
#endif

constexpr int kUartNum = CONFIG_MALGRIND_UART_NUM;
constexpr int kBaud = CONFIG_MALGRIND_UART_BAUD;
constexpr int kTxGpio = CONFIG_MALGRIND_UART_TX_GPIO;
constexpr int kRxGpio = CONFIG_MALGRIND_UART_RX_GPIO;
static_assert(kUartNum >= 0 && kUartNum < SOC_UART_HP_NUM, "CONFIG_MALGRIND_UART_NUM: this chip has no such UART");
static_assert(kBaud > 0, "CONFIG_MALGRIND_UART_BAUD must be positive");
constexpr uart_port_t kTransportUart = static_cast<uart_port_t>(kUartNum);

#if defined(CONFIG_ESP_CONSOLE_UART) && CONFIG_ESP_CONSOLE_UART && defined(CONFIG_ESP_CONSOLE_UART_NUM)
constexpr bool kSharesConsole = CONFIG_ESP_CONSOLE_UART_NUM == kUartNum;
#else
constexpr bool kSharesConsole = false;
#endif

#if defined(CONFIG_ESP_CONSOLE_UART_BAUDRATE)
constexpr int kConsoleBaud = CONFIG_ESP_CONSOLE_UART_BAUDRATE;
#else
constexpr int kConsoleBaud = 0;
#endif

int pin_or_keep(int gpio) noexcept { return gpio >= 0 ? gpio : UART_PIN_NO_CHANGE; }

bool transport_init() {
    if (!kSharesConsole) {
        uart_config_t cfg{};
        cfg.baud_rate = kBaud;
        cfg.data_bits = UART_DATA_8_BITS;
        cfg.parity = UART_PARITY_DISABLE;
        cfg.stop_bits = UART_STOP_BITS_1;
        cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
        cfg.source_clk = UART_SCLK_DEFAULT;
        if (uart_param_config(kTransportUart, &cfg) != ESP_OK) {
            ESP_LOGE(kTag, "UART%d configuration failed", kUartNum);
            return false;
        }
        if (uart_set_pin(kTransportUart, pin_or_keep(kTxGpio), pin_or_keep(kRxGpio), UART_PIN_NO_CHANGE,
                         UART_PIN_NO_CHANGE) != ESP_OK) {
            ESP_LOGE(kTag, "UART%d pin setup failed (tx %d, rx %d)", kUartNum, kTxGpio, kRxGpio);
            return false;
        }
    } else {
        // The console already configured this port; only change what the run settings override.
        if (kBaud != kConsoleBaud && uart_set_baudrate(kTransportUart, static_cast<std::uint32_t>(kBaud)) != ESP_OK) {
            ESP_LOGE(kTag, "UART%d baud change to %d failed", kUartNum, kBaud);
            return false;
        }
        if ((kTxGpio >= 0 || kRxGpio >= 0) &&
            uart_set_pin(kTransportUart, pin_or_keep(kTxGpio), pin_or_keep(kRxGpio), UART_PIN_NO_CHANGE,
                         UART_PIN_NO_CHANGE) != ESP_OK) {
            ESP_LOGE(kTag, "UART%d pin setup failed (tx %d, rx %d)", kUartNum, kTxGpio, kRxGpio);
            return false;
        }
    }
    if (!uart_is_driver_installed(kTransportUart) &&
        uart_driver_install(kTransportUart, 256, 4096, 0, nullptr, 0) != ESP_OK) {
        ESP_LOGE(kTag, "UART%d driver install failed", kUartNum);
        return false;
    }
    // Console + frames share the port through the interrupt-driven driver; plain stdout would busy-wait.
    if (kSharesConsole) uart_vfs_dev_use_driver(kTransportUart);
    return true;
}

void transport_write(const std::uint8_t* src, std::size_t n) {
    uart_write_bytes(kTransportUart, src, n); // blocks only if the TX ring buffer is full
}

int transport_read(std::uint8_t* dst, std::size_t cap) {
    const int n = uart_read_bytes(kTransportUart, dst, static_cast<std::uint32_t>(cap), 0);
    return n > 0 ? n : 0;
}

#endif

#ifdef __riscv
constexpr Arch kArch = Arch::RiscV32;
#else
constexpr Arch kArch = Arch::Xtensa;
#endif

static_assert(portNUM_PROCESSORS <= kMaxCores, "portNUM_PROCESSORS exceeds kMaxCores");

// Innermost frames that belong to the sampler, not to the program: gptimer_default_isr and
// _xt_lowint1 (seen in raw stacks on ESP-IDF 5.3.1). If an IDF update changes the interrupt path,
// the viewer shows the extra frames at the leaves; adjust with -DMALGRIND_ESP32_SKIP=n.
#ifndef MALGRIND_ESP32_SKIP
#define MALGRIND_ESP32_SKIP 2
#endif
constexpr unsigned kSkip = MALGRIND_ESP32_SKIP;

// Interrupt entry/exit (_xt_lowint1 context save, gptimer_default_isr, return) runs outside the
// callback and cannot be timed from inside it. Calibration: ~1400 cycles at 160 MHz, found by A/B
// against the baseline firmware (see README, "measuring overhead"). Recalibrate if IDF or the
// CPU clock changes.
#ifndef MALGRIND_ESP32_DISPATCH_CYCLES
#define MALGRIND_ESP32_DISPATCH_CYCLES 1400
#endif

Profiler* g_profiler = nullptr;
std::atomic<bool> g_sampling{false};
gptimer_handle_t g_timers[kMaxCores]{};
bool g_timer_running[kMaxCores]{};
std::atomic<unsigned> g_timers_ready{0};
std::uint16_t g_default_rate_hz = kDefaultRateHz;

constexpr std::uint16_t clamp_rate(std::uint16_t rate_hz) noexcept {
    if (rate_hz < kMinRateHz) return kMinRateHz;
    if (rate_hz > kMaxRateHz) return kMaxRateHz;
    return rate_hz;
}

std::uint32_t elapsed_ms(TickType_t now, TickType_t since) noexcept {
    return static_cast<std::uint32_t>(pdTICKS_TO_MS(static_cast<TickType_t>(now - since)));
}

void copy_task_name(char (&dst)[kTaskNameLen], const char* src) noexcept {
    std::memset(dst, 0, kTaskNameLen);
    if (!src) return;
    for (std::size_t i = 0; i < kTaskNameLen && src[i] != '\0'; ++i) {
        dst[i] = src[i];
    }
}

[[gnu::always_inline]] inline unsigned capture_backtrace(std::uint32_t* pcs, unsigned max_depth,
                                                         unsigned skip) noexcept {
    esp_backtrace_frame_t frame{};
    esp_backtrace_get_start(&frame.pc, &frame.sp, &frame.next_pc);
    frame.exc_frame = nullptr;

    unsigned n = 0, seen = 0;
    const bool ok = esp_stack_ptr_is_sane(frame.sp);
    while (ok && n < max_depth) {
        if (seen++ >= skip) pcs[n++] = esp_cpu_process_stack_pc(frame.pc);
        if (frame.next_pc == 0 || !esp_backtrace_get_next_frame(&frame)) break;
    }
    return n;
}

#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
// Stack overflow detection enables CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY=y via sdkconfig.memcheck, while
// vApplicationStackOverflowHook is left to ESP-IDF (IDF 5.3 defines it strongly, so overriding it in an agent
// component risks a multiple-definition link error, and IDF aborts immediately on overflow).
EventQueue<256, 16> g_events;
// The agent's own copies of allocation addresses: left out of the leak scan's roots (they would keep every recent block reachable).
AllocEvent g_flush_allocs[32]{};
ErrorEvent g_flush_errors[16]{};
std::uint8_t g_flush_tx[2560]{};
portMUX_TYPE g_event_mux = portMUX_INITIALIZER_UNLOCKED;
std::atomic<int> g_hook_depth[kMaxCores]{};
std::atomic<std::uint32_t> g_analyses{0};
std::atomic<TickType_t> g_sampling_start{0};

struct HookGuard {
    std::atomic<int>& depth;
    bool active;
    [[gnu::always_inline]] explicit HookGuard(std::atomic<int>& d) noexcept
        : depth(d), active(d.fetch_add(1, std::memory_order_acquire) == 0) {}
    [[gnu::always_inline]] ~HookGuard() { depth.fetch_sub(1, std::memory_order_release); }
    HookGuard(const HookGuard&) = delete;
    HookGuard& operator=(const HookGuard&) = delete;
};

[[gnu::always_inline]] inline std::uint32_t clamp_u32(std::size_t v) noexcept {
    const std::uint64_t v64 = static_cast<std::uint64_t>(v);
    return v64 > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(v64);
}

[[gnu::always_inline]] inline std::uint32_t hook_time_ms() noexcept {
    return elapsed_ms(xTaskGetTickCount(), g_sampling_start.load(std::memory_order_acquire));
}

[[gnu::always_inline]] inline bool hook_ready(std::uint32_t cap_bit, unsigned& core) noexcept {
    if (!g_sampling.load(std::memory_order_acquire)) return false;
    if (!(g_analyses.load(std::memory_order_relaxed) & cap_bit)) return false;
    if (xPortInIsrContext() != 0) return false;
    core = static_cast<unsigned>(xPortGetCoreID());
    return core < kMaxCores;
}

void on_alloc_failed(size_t size, uint32_t /*caps*/, const char* function_name) {
    unsigned core = 0;
    if (!hook_ready(kCapErrors, core)) return;
    HookGuard guard(g_hook_depth[core]);
    if (!guard.active) return;

    ErrorEvent ev{};
    ev.t_ms = hook_time_ms();
    ev.code = kErrAllocFailed;
    ev.arg = clamp_u32(size);
    const char* task_name = xTaskGetCurrentTaskHandle() ? pcTaskGetName(nullptr) : nullptr;
    copy_task_name(ev.name, (task_name && task_name[0] != '\0') ? task_name : function_name);
    ev.depth = static_cast<std::uint8_t>(capture_backtrace(ev.pcs, kMaxDepth, 0));

    portENTER_CRITICAL(&g_event_mux);
    (void)g_events.push_error(ev);
    portEXIT_CRITICAL(&g_event_mux);
}

void send_error_frame(std::uint8_t* buf, std::size_t cap, const ErrorEvent& ev) {
    const std::size_t n = encode_error(buf, cap, ev);
    if (n > 0) transport_write(buf, n);
}

void flush_memcheck(std::uint16_t& alloc_seq, std::uint16_t& error_seq, std::uint32_t t_ms,
                    std::uint32_t analyses) {
    auto& alloc_batch = g_flush_allocs;
    auto& error_batch = g_flush_errors;
    auto& tx_buf = g_flush_tx;
    static_assert(sizeof(tx_buf) >= 4 + 2 + 2 + 4 + 32 * (14 + 4 * kMaxDepth) + 4);

    constexpr std::size_t kMaxBatchesPerFlush = 8;
    for (std::size_t b = 0; b < kMaxBatchesPerFlush; ++b) {
        std::size_t n_allocs = 0;
        {
            portENTER_CRITICAL(&g_event_mux);
            n_allocs = g_events.pop_allocs(alloc_batch, 32);
            portEXIT_CRITICAL(&g_event_mux);
        }
        if (n_allocs == 0) break;
        if (analyses & kCapAllocs) {
            const std::size_t n_bytes =
                encode_allocs(tx_buf, sizeof(tx_buf), alloc_seq++, alloc_batch, n_allocs);
            if (n_bytes > 0) transport_write(tx_buf, n_bytes);
        }
        if (n_allocs < 32) break;
    }

    std::size_t n_errors = 0;
    std::uint32_t dropped = 0;
    {
        portENTER_CRITICAL(&g_event_mux);
        while (n_errors < 16 && g_events.pop_error(error_batch[n_errors])) {
            ++n_errors;
        }
        dropped = g_events.take_dropped();
        portEXIT_CRITICAL(&g_event_mux);
    }
    if (analyses & kCapErrors) {
        for (std::size_t i = 0; i < n_errors; ++i) {
            error_batch[i].seq = error_seq++;
            send_error_frame(tx_buf, sizeof(tx_buf), error_batch[i]);
        }
    }
    if (dropped > 0) {
        ErrorEvent drop_ev{};
        drop_ev.seq = error_seq++;
        drop_ev.t_ms = t_ms;
        drop_ev.code = kErrEventsDropped;
        drop_ev.arg = dropped;
        copy_task_name(drop_ev.name, "events");
        send_error_frame(tx_buf, sizeof(tx_buf), drop_ev);
    }
}

constexpr std::uint32_t kPsramIntegrityMs = 15000;

void check_heap_integrity(std::uint16_t& error_seq, std::uint32_t t_ms, bool& heap_corrupt_reported,
                          bool check_psram) {
    bool ok = heap_caps_check_integrity(MALLOC_CAP_INTERNAL, false);
    if (ok && check_psram && heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0) {
        ok = heap_caps_check_integrity(MALLOC_CAP_SPIRAM, false);
    }
    if (!ok) {
        if (!heap_corrupt_reported) {
            heap_corrupt_reported = true;
            static std::uint8_t err_buf[128]{};
            static_assert(sizeof(err_buf) >= 4 + 2 + 2 + (2 + 4 + 1 + 4 + kTaskNameLen + 1 + 4 * kMaxDepth) + 4);
            ErrorEvent err{};
            err.seq = error_seq++;
            err.t_ms = t_ms;
            err.code = kErrHeapCorrupt;
            err.arg = 0;
            copy_task_name(err.name, "heap_check");
            send_error_frame(err_buf, sizeof(err_buf), err);
        }
    } else {
        heap_corrupt_reported = false;
    }
}

// Reachability scan of internal + external heaps (see core/include/malgrind/leakscan.hpp), run from flusher_task only.
// Heap poisoning (forced on by sdkconfig.memcheck) puts a head in front of every user block: {canary, alloc_size}.
struct PoisonHead {
    std::uint32_t canary;
    std::size_t alloc_size;
};
constexpr std::uint32_t kHeadCanary = 0xABBA1234u; // HEAD_CANARY_PATTERN of IDF's multi_heap_poisoning.c
constexpr std::size_t kScanSlack = 32;             // blocks allocated between scans/walks
constexpr std::size_t kScanPartEntries = 32;
constexpr std::size_t kScanMaxLost = 1024;
constexpr std::size_t kScanTxBytes = 512;
static_assert(kScanTxBytes >= 4 + 2 + 2 + 21 + kScanPartEntries * 13 + 4);

struct HeapFill {
    ScanBlock* out;
    std::size_t cap;
    std::size_t n;
    std::uintptr_t skip; // the scan's own buffer
    std::uintptr_t min_addr;
    std::uintptr_t max_addr;
    bool overflow;
};

bool walk_count(walker_heap_into_t, walker_block_info_t block, void* user) {
    if (block.used) ++*static_cast<std::size_t*>(user);
    return true;
}

bool walk_fill(walker_heap_into_t, walker_block_info_t block, void* user) {
    auto& fill = *static_cast<HeapFill*>(user);
    if (!block.used || block.size < sizeof(PoisonHead)) return true;
    const auto* head = static_cast<const PoisonHead*>(block.ptr);
    const auto user_addr = reinterpret_cast<std::uintptr_t>(block.ptr) + sizeof(PoisonHead);
    if (head->canary != kHeadCanary || head->alloc_size > block.size - sizeof(PoisonHead) || user_addr == fill.skip) {
        return true;
    }
    if (fill.n >= fill.cap) {
        fill.overflow = true;
        return true;
    }
    fill.out[fill.n++] = ScanBlock{.addr = user_addr, .size = head->alloc_size};
    const std::uintptr_t block_end = user_addr + (head->alloc_size ? head->alloc_size : 1);
    if (fill.min_addr == 0 || user_addr < fill.min_addr) fill.min_addr = user_addr;
    if (block_end > fill.max_addr) fill.max_addr = block_end;
    return true;
}

std::size_t align4(std::size_t n) { return (n + 3) & ~std::size_t{3}; }

void* alloc_scan_scratch(std::size_t total, bool has_psram) {
    void* mem = nullptr;
    if (has_psram) {
        mem = heap_caps_malloc(total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!mem) {
        mem = heap_caps_malloc(total, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!mem) {
        ESP_LOGW(kTag, "leak scan OOM allocating %u bytes scratch", static_cast<unsigned>(total));
    }
    return mem;
}

void run_leak_scan(std::uint16_t seq, std::uint32_t t_ms) {
    static TaskStatus_t tasks[kMaxRawTasks]{};
    static std::size_t prev_blocks = 128;

    const unsigned core = static_cast<unsigned>(xPortGetCoreID());
    if (core >= kMaxCores) return;
    HookGuard guard(g_hook_depth[core]); // the scan's own allocations are not events

    const std::int64_t scan_t0 = esp_timer_get_time();
    const bool has_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;

    auto layout_total = [](std::size_t cap, std::size_t& work_at, std::size_t& part_at, std::size_t& tx_at,
                           std::size_t& handles_at) {
        work_at = align4(cap * sizeof(ScanBlock));
        part_at = align4(work_at + cap * sizeof(std::uint32_t));
        tx_at = part_at + sizeof(LeakEntry) * kScanPartEntries;
        handles_at = align4(tx_at + kScanTxBytes);
        return handles_at + sizeof(std::uintptr_t) * kMaxRawTasks;
    };

    std::size_t cap = prev_blocks + kScanSlack;
    std::size_t work_at = 0, part_at = 0, tx_at = 0, handles_at = 0;
    void* mem = alloc_scan_scratch(layout_total(cap, work_at, part_at, tx_at, handles_at), has_psram);
    if (!mem) return;

    ScanMetaRange meta_ranges[4]{};
    std::uint8_t n_meta_ranges = 0;
    std::uint8_t regions_mask = 0;
    std::size_t n_blocks = 0;

    auto do_walks = [&](ScanBlock* blocks_out, std::size_t capacity, std::uintptr_t skip_addr, bool& overflow) {
        n_meta_ranges = 0;
        regions_mask = 0;
        overflow = false;

        // IDF heap_caps_walk uses AND semantics across caps: walk internal and external separately.
        HeapFill fill_int{blocks_out, capacity, 0, skip_addr, 0, 0, false};
        heap_caps_walk(MALLOC_CAP_INTERNAL, walk_fill, &fill_int);
        if (fill_int.max_addr > fill_int.min_addr) {
            meta_ranges[n_meta_ranges++] = {kScanRegionInternal, static_cast<std::uint32_t>(fill_int.min_addr),
                                            static_cast<std::uint32_t>(fill_int.max_addr)};
            regions_mask |= static_cast<std::uint8_t>(1u << kScanRegionInternal);
        }
        std::size_t count = fill_int.n;
        overflow = fill_int.overflow;

        if (has_psram) {
            HeapFill fill_ext{blocks_out + count, capacity - count, 0, skip_addr, 0, 0, false};
            heap_caps_walk(MALLOC_CAP_SPIRAM, walk_fill, &fill_ext);
            if (fill_ext.max_addr > fill_ext.min_addr && n_meta_ranges < 4) {
                meta_ranges[n_meta_ranges++] = {kScanRegionExternal, static_cast<std::uint32_t>(fill_ext.min_addr),
                                                static_cast<std::uint32_t>(fill_ext.max_addr)};
                regions_mask |= static_cast<std::uint8_t>(1u << kScanRegionExternal);
            }
            count += fill_ext.n;
            overflow = overflow || fill_ext.overflow;
        }
        return count;
    };

    auto* base = static_cast<std::uint8_t*>(mem);
    auto* blocks = reinterpret_cast<ScanBlock*>(base);
    bool overflow = false;
    n_blocks = do_walks(blocks, cap, reinterpret_cast<std::uintptr_t>(mem), overflow);

    if (overflow) {
        heap_caps_free(mem);
        std::size_t used = 0;
        heap_caps_walk(MALLOC_CAP_INTERNAL, walk_count, &used);
        if (has_psram) heap_caps_walk(MALLOC_CAP_SPIRAM, walk_count, &used);
        cap = used + kScanSlack;
        mem = alloc_scan_scratch(layout_total(cap, work_at, part_at, tx_at, handles_at), has_psram);
        if (!mem) return;
        base = static_cast<std::uint8_t*>(mem);
        blocks = reinterpret_cast<ScanBlock*>(base);
        n_blocks = do_walks(blocks, cap, reinterpret_cast<std::uintptr_t>(mem), overflow);
    }

    prev_blocks = n_blocks;
    auto* work = reinterpret_cast<std::uint32_t*>(base + work_at);
    auto* part = reinterpret_cast<LeakEntry*>(base + part_at);
    auto* tx = base + tx_at;
    auto* handles = reinterpret_cast<std::uintptr_t*>(base + handles_at);

    auto by_addr = [](const ScanBlock& a, const ScanBlock& b) { return a.addr < b.addr; };
    if (!std::is_sorted(blocks, blocks + n_blocks, by_addr)) {
        std::sort(blocks, blocks + n_blocks, by_addr);
    }

    // This task's stack: only what is live (from this frame up) is read; the dead part below keeps old pointers, such as
    // the block addresses the heap walk just passed through here.
    const auto sp = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
    const auto after = std::upper_bound(blocks, blocks + n_blocks, sp, [](std::uintptr_t v, const ScanBlock& x) { return v < x.addr; });
    if (after != blocks && sp < (after - 1)->addr + (after - 1)->size) (after - 1)->scan_from = sp;

    // Roots: .data and .bss (minus the agent's own buffers), optional external static segments, and task handles.
    const UBaseType_t ntasks = uxTaskGetSystemState(tasks, static_cast<UBaseType_t>(kMaxRawTasks), nullptr);
    const std::size_t nhandles = std::min<std::size_t>(ntasks, kMaxRawTasks);
    for (std::size_t i = 0; i < nhandles; ++i) handles[i] = reinterpret_cast<std::uintptr_t>(tasks[i].xHandle);

    auto span = [](const void* p, std::size_t n) {
        return ScanRange{reinterpret_cast<std::uintptr_t>(p), reinterpret_cast<std::uintptr_t>(p) + n};
    };
    ScanRange skip[] = {span(&g_events, sizeof g_events), span(g_flush_allocs, sizeof g_flush_allocs),
                        span(g_flush_errors, sizeof g_flush_errors), span(g_flush_tx, sizeof g_flush_tx),
                        span(tasks, sizeof tasks), span(g_task_raw, sizeof g_task_raw),
                        span(g_task_prev, sizeof g_task_prev)};
    std::sort(std::begin(skip), std::end(skip), [](const ScanRange& a, const ScanRange& b) { return a.begin < b.begin; });
    ScanRange roots[5 + std::size(skip)];
    std::size_t nroots = 0;
    roots[nroots++] = {reinterpret_cast<std::uintptr_t>(&_data_start), reinterpret_cast<std::uintptr_t>(&_data_end)};
    roots[nroots++] = span(handles, nhandles * sizeof(std::uintptr_t));
#if defined(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY) && CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY
    roots[nroots++] = {reinterpret_cast<std::uintptr_t>(&_ext_ram_bss_start),
                       reinterpret_cast<std::uintptr_t>(&_ext_ram_bss_end)};
#endif
#if defined(CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY) && CONFIG_SPIRAM_ALLOW_NOINIT_SEG_EXTERNAL_MEMORY
    roots[nroots++] = {reinterpret_cast<std::uintptr_t>(&_ext_ram_noinit_start),
                       reinterpret_cast<std::uintptr_t>(&_ext_ram_noinit_end)};
#endif
    const auto bss_end = reinterpret_cast<std::uintptr_t>(&_bss_end);
    std::uintptr_t at = reinterpret_cast<std::uintptr_t>(&_bss_start);
    for (const ScanRange& hole : skip) {
        if (hole.begin >= bss_end || hole.end <= at) continue; // not in .bss, or behind what is done
        if (hole.begin > at) roots[nroots++] = {at, hole.begin};
        at = hole.end;
    }
    if (at < bss_end) roots[nroots++] = {at, bss_end};

    ScanOptions scan_opts{};
    scan_opts.on_chunk = [](void*) { vTaskDelay(1); };
    scan_opts.chunk_words = 8192;
    leak_scan(blocks, n_blocks, roots, nroots, work, scan_opts);

    const std::int64_t scan_elapsed = esp_timer_get_time() - scan_t0;
    const std::uint32_t scan_us = scan_elapsed > 0 ? static_cast<std::uint32_t>(scan_elapsed) : 0u;

    std::uint32_t reachable_bytes = 0, lost = 0, lost_untruncated = 0;
    for (std::size_t i = 0; i < n_blocks; ++i) {
        if (blocks[i].state == kLeakReachable) reachable_bytes += static_cast<std::uint32_t>(blocks[i].size);
        else {
            ++lost_untruncated;
            if (lost < kScanMaxLost) ++lost;
        }
    }

#if CONFIG_MALGRIND_LEAKSCAN_WHY
    // Why is a block not lost? The newest reachable 64-byte blocks, and where the word that reached them lives.
    if (seq < 4) {
        int shown = 0;
        for (std::size_t i = n_blocks; i-- > 0 && shown < 6;) {
            const ScanBlock& b = blocks[i];
            if (b.state != kLeakReachable || b.size != 64) continue;
            ++shown;
            const char* where = "?";
            char buf[64];
            if (b.ref_from >= reinterpret_cast<std::uintptr_t>(&_bss_start) && b.ref_from < bss_end) {
                std::snprintf(buf, sizeof buf, ".bss+0x%x", static_cast<unsigned>(b.ref_from - reinterpret_cast<std::uintptr_t>(&_bss_start)));
                where = buf;
            } else if (b.ref_from >= reinterpret_cast<std::uintptr_t>(&_data_start) && b.ref_from < reinterpret_cast<std::uintptr_t>(&_data_end)) {
                std::snprintf(buf, sizeof buf, ".data+0x%x", static_cast<unsigned>(b.ref_from - reinterpret_cast<std::uintptr_t>(&_data_start)));
                where = buf;
            } else if (b.ref_from >= reinterpret_cast<std::uintptr_t>(handles) && b.ref_from < reinterpret_cast<std::uintptr_t>(handles + nhandles)) {
                where = "task handle";
            } else {
                const auto holder = std::upper_bound(blocks, blocks + n_blocks, b.ref_from, [](std::uintptr_t v, const ScanBlock& x) { return v < x.addr; });
                if (holder != blocks) {
                    const ScanBlock& h = *(holder - 1);
                    const char* task = "block";
                    for (std::size_t t = 0; t < nhandles; ++t) {
                        if (reinterpret_cast<std::uintptr_t>(tasks[t].pxStackBase) == h.addr) task = tasks[t].pcTaskName;
                    }
                    std::snprintf(buf, sizeof buf, "%s %x+%u sz=%u", task, static_cast<unsigned>(h.addr), static_cast<unsigned>(b.ref_from - h.addr), static_cast<unsigned>(h.size));
                    where = buf;
                }
            }
            ESP_LOGW(kTag, "scan %u: block %x (64 B) reachable via word %x in %s", static_cast<unsigned>(seq),
                     static_cast<unsigned>(b.addr), static_cast<unsigned>(b.ref_from), where);
        }
    }
#endif

    // ponytail: only the first 1024 lost blocks are sent; a scan with more is already hopeless to read.
    std::size_t next = 0, sent = 0;
    do {
        std::size_t n = 0;
        for (; next < n_blocks && n < kScanPartEntries && sent + n < lost; ++next) {
            if (blocks[next].state == kLeakReachable) continue;
            part[n++] = {static_cast<std::uint32_t>(blocks[next].addr), static_cast<std::uint32_t>(blocks[next].size),
                         static_cast<std::uint32_t>(blocks[next].min_ref), blocks[next].state};
        }
        sent += n;
        const LeakPart header{seq, t_ms, sent >= lost, static_cast<std::uint32_t>(n_blocks), reachable_bytes, lost};
        const std::size_t bytes = encode_leaks(tx, kScanTxBytes, header, part, n);
        if (bytes > 0) transport_write(tx, bytes);
    } while (sent < lost);

    ScanMeta meta{};
    meta.seq = seq;
    meta.scan_us = scan_us;
    meta.regions_mask = regions_mask;
    meta.lost_untruncated = lost_untruncated > 0xFFFFu ? 0xFFFFu : static_cast<std::uint16_t>(lost_untruncated);
    meta.n_ranges = n_meta_ranges;
    for (std::uint8_t i = 0; i < n_meta_ranges; ++i) meta.ranges[i] = meta_ranges[i];
    const std::size_t meta_bytes = encode_scan_meta(tx, kScanTxBytes, meta);
    if (meta_bytes > 0) transport_write(tx, meta_bytes);

    heap_caps_free(mem);
}
#endif

// Runs in the timer interrupt of the core it samples. Everything it touches is IRAM or DRAM.
bool IRAM_ATTR on_alarm(gptimer_handle_t, const gptimer_alarm_event_data_t*, void*) {
    if (!g_sampling.load(std::memory_order_acquire)) return false;
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
    if (!(g_analyses.load(std::memory_order_relaxed) & kCapSamples)) return false;
#endif
    const std::uint32_t t0 = esp_cpu_get_cycle_count();
    std::uint32_t pcs[kMaxDepth];
    const unsigned n = capture_backtrace(pcs, kMaxDepth, kSkip);
    g_profiler->record(xPortGetCoreID(), pcs, n, esp_cpu_get_cycle_count() - t0 + MALGRIND_ESP32_DISPATCH_CYCLES);
    return false;
}

// One of these runs pinned to each core: the timer interrupt is allocated on the core that enables it.
struct TimerJob {
    unsigned core;
    std::uint16_t rate_hz;
    bool start_sampling;
};

void timer_task(void* arg) {
    const TimerJob job = *static_cast<TimerJob*>(arg);
    gptimer_handle_t timer = nullptr;
    gptimer_config_t cfg{};
    cfg.clk_src = GPTIMER_CLK_SRC_DEFAULT;
    cfg.direction = GPTIMER_COUNT_UP;
    cfg.resolution_hz = 1'000'000;
    gptimer_alarm_config_t alarm{};
    alarm.alarm_count = 1'000'000u / job.rate_hz;
    alarm.flags.auto_reload_on_alarm = true;
    gptimer_event_callbacks_t cbs{};
    cbs.on_alarm = on_alarm;
    if (gptimer_new_timer(&cfg, &timer) == ESP_OK && gptimer_set_alarm_action(timer, &alarm) == ESP_OK &&
        gptimer_register_event_callbacks(timer, &cbs, nullptr) == ESP_OK && gptimer_enable(timer) == ESP_OK) {
        g_timers[job.core] = timer;
        if (job.start_sampling) {
            if (gptimer_start(timer) == ESP_OK) {
                g_timer_running[job.core] = true;
                ESP_LOGI(kTag, "sampling core %u at %u Hz", job.core, 1'000'000u / (1'000'000u / job.rate_hz));
            } else {
                ESP_LOGE(kTag, "timer start failed on core %u", job.core);
            }
        } else {
            ESP_LOGI(kTag, "timer ready on core %u (sleeping)", job.core);
        }
    } else {
        if (timer != nullptr) gptimer_del_timer(timer);
        ESP_LOGE(kTag, "timer setup failed on core %u", job.core);
    }
    g_timers_ready.fetch_add(1, std::memory_order_release);
    vTaskDelete(nullptr);
}

void send_hello(std::uint16_t seq, bool sampling, std::uint32_t analyses) {
    const TargetInfo& info = g_profiler->info();
    std::uint8_t buf[64];
    const HelloPayload hello{
        .seq = seq,
        .arch = info.arch,
        .ncores = info.num_cores,
        .cpu_hz = info.cpu_hz,
        .agent_ver = kAgentVersion,
        .caps = kSupportedCaps,
        .state = static_cast<std::uint8_t>(sampling ? 1 : 0),
        .rate_hz = g_profiler->rate_hz(),
        .analyses = analyses,
    };
    const std::size_t n = encode_hello(buf, sizeof(buf), hello);
    if (n > 0) transport_write(buf, n);
}

// Called from flusher_task only (never from the timer ISR).
void send_heap_stats(std::uint16_t seq, std::uint32_t t_ms) {
    malgrind::HeapRegion regions[3]{};
    std::size_t count = 0;

    auto add_region = [&](std::uint8_t id, std::uint32_t caps, bool required) {
        multi_heap_info_t info{};
        heap_caps_get_info(&info, caps);
        const std::size_t total = info.total_free_bytes + info.total_allocated_bytes;
        if (!required && total == 0) return;
        regions[count++] = {
            .region = id,
            .total = static_cast<std::uint32_t>(total),
            .free = static_cast<std::uint32_t>(info.total_free_bytes),
            .min_free = static_cast<std::uint32_t>(info.minimum_free_bytes),
            .largest = static_cast<std::uint32_t>(info.largest_free_block),
        };
    };

    add_region(kHeapInternal, MALLOC_CAP_INTERNAL, true);
    add_region(kHeapExternal, MALLOC_CAP_SPIRAM, false);
    add_region(kHeapIram, MALLOC_CAP_EXEC, false);

    std::uint8_t buf[96];
    const std::size_t n = encode_heap(buf, sizeof(buf), seq, t_ms, regions, count);
    if (n > 0) transport_write(buf, n);
}

std::uint8_t task_core(const TaskStatus_t& st) noexcept {
#ifdef CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID
    if (st.xCoreID == static_cast<BaseType_t>(tskNO_AFFINITY) || st.xCoreID < 0) return 0xffu;
    return static_cast<std::uint8_t>(st.xCoreID);
#else
    (void)st;
    return 0xffu;
#endif
}

// Called from flusher_task only (not thread-safe, never from the timer ISR).
// Captures up to kMaxRawTasks (64) tasks and caps encoded output at kMaxEncodedTasks (32),
// keeping the highest-delta tasks if more than 32 exist.
void send_task_stats(std::uint16_t seq, std::uint32_t t_ms, bool reset_history) {
    auto& raw = g_task_raw;
    auto& prev = g_task_prev;
    static std::size_t prev_count = 0;
    static bool has_prev_total = false;
    static std::uint32_t prev_total_rt = 0;
    static TaskSample out[kMaxEncodedTasks]{};
    static std::uint8_t task_buf[1280]{};
    static_assert(sizeof(task_buf) >= 12 + 11 + kMaxEncodedTasks * 33);

    if (reset_history) {
        prev_count = 0;
        has_prev_total = false;
        prev_total_rt = 0;
    }

    using RunTimeCounter = decltype(raw[0].ulRunTimeCounter);
    RunTimeCounter raw_total_rt = 0;
    const UBaseType_t got = uxTaskGetSystemState(raw, static_cast<UBaseType_t>(kMaxRawTasks), &raw_total_rt);
    if (got == 0) return;

    std::size_t n_raw = static_cast<std::size_t>(got);
    if (n_raw > kMaxRawTasks) n_raw = kMaxRawTasks;

    const std::uint32_t total_rt = static_cast<std::uint32_t>(raw_total_rt);
    const std::uint32_t total_delta = has_prev_total ? static_cast<std::uint32_t>(total_rt - prev_total_rt) : 0u;

    std::uint32_t deltas[kMaxRawTasks]{};
    std::size_t order[kMaxRawTasks]{};
    for (std::size_t i = 0; i < n_raw; ++i) {
        order[i] = i;
        const std::uint32_t now_rt = static_cast<std::uint32_t>(raw[i].ulRunTimeCounter);
        for (std::size_t j = 0; j < prev_count; ++j) {
            if (prev[j].handle == raw[i].xHandle) {
                deltas[i] = static_cast<std::uint32_t>(now_rt - prev[j].runtime);
                break;
            }
        }
    }

    for (std::size_t i = 0; i < n_raw; ++i) {
        prev[i] = {raw[i].xHandle, static_cast<std::uint32_t>(raw[i].ulRunTimeCounter)};
    }
    prev_count = n_raw;
    prev_total_rt = total_rt;
    has_prev_total = true;

    std::size_t n_out = n_raw;
    if (n_raw > kMaxEncodedTasks) {
        n_out = kMaxEncodedTasks;
        for (std::size_t i = 0; i < n_out; ++i) {
            std::size_t best = i;
            for (std::size_t j = i + 1; j < n_raw; ++j) {
                const std::size_t a = order[j];
                const std::size_t b = order[best];
                if (deltas[a] > deltas[b] ||
                    (deltas[a] == deltas[b] && raw[a].ulRunTimeCounter > raw[b].ulRunTimeCounter)) {
                    best = j;
                }
            }
            if (best != i) {
                const std::size_t tmp = order[i];
                order[i] = order[best];
                order[best] = tmp;
            }
        }
    }

    for (std::size_t i = 0; i < n_out; ++i) {
        const TaskStatus_t& st = raw[order[i]];
        TaskSample& sample = out[i];
        sample.handle = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(st.xHandle));
        copy_task_name(sample.name, st.pcTaskName);
        sample.prio = static_cast<std::uint8_t>(st.uxCurrentPriority);
        sample.core = task_core(st);
        sample.state = static_cast<std::uint8_t>(st.eCurrentState);
        sample.runtime = deltas[order[i]];
        sample.stack_hwm =
            static_cast<std::uint32_t>(st.usStackHighWaterMark) * static_cast<std::uint32_t>(sizeof(StackType_t));
    }

    const std::size_t n_bytes = encode_tasks(task_buf, sizeof(task_buf), seq, t_ms, total_delta, out, n_out);
    if (n_bytes > 0) transport_write(task_buf, n_bytes);
}

void stop_timers() {
    for (unsigned core = 0; core < portNUM_PROCESSORS; ++core) {
        if (g_timers[core] && g_timer_running[core]) {
            if (gptimer_stop(g_timers[core]) != ESP_OK) {
                ESP_LOGE(kTag, "timer stop failed on core %u", core);
            }
            g_timer_running[core] = false;
        }
    }
}

void configure_timers(std::uint16_t rate_hz) {
    gptimer_alarm_config_t alarm{};
    alarm.alarm_count = 1'000'000u / rate_hz;
    alarm.reload_count = 0;
    alarm.flags.auto_reload_on_alarm = true;
    for (unsigned core = 0; core < portNUM_PROCESSORS; ++core) {
        if (!g_timers[core]) continue;
        // Reset counter before lowering alarm_count so the counter cannot sit past the new threshold.
        gptimer_set_raw_count(g_timers[core], 0);
        if (gptimer_set_alarm_action(g_timers[core], &alarm) != ESP_OK) {
            ESP_LOGE(kTag, "timer alarm update failed on core %u", core);
        }
    }
}

void start_timers() {
    for (unsigned core = 0; core < portNUM_PROCESSORS; ++core) {
        if (g_timers[core] && !g_timer_running[core]) {
            if (gptimer_start(g_timers[core]) == ESP_OK) {
                g_timer_running[core] = true;
            } else {
                ESP_LOGE(kTag, "timer start failed on core %u", core);
            }
        }
    }
}

void flush_samples(std::uint32_t& flush_cycles) {
    const std::uint32_t start = esp_cpu_get_cycle_count();
    std::uint32_t waiting = 0; // time spent blocked in the transport or in settle: not CPU cost
    g_profiler->flush(
        [&](const std::uint8_t* d, std::size_t n) {
            const std::uint32_t t = esp_cpu_get_cycle_count();
            transport_write(d, n); // blocks only if the TX buffer is full
            waiting += esp_cpu_get_cycle_count() - t;
        },
        [&] {
            const std::uint32_t t = esp_cpu_get_cycle_count();
            vTaskDelay(2 + pdMS_TO_TICKS(5)); // longer than one sample period on any tick rate
            waiting += esp_cpu_get_cycle_count() - t;
        },
        flush_cycles);
    flush_cycles = esp_cpu_get_cycle_count() - start - waiting;
}

void flusher_task(void*) {
    bool sampling = g_sampling.load(std::memory_order_acquire);
    std::uint32_t analyses = sampling ? kSupportedCaps : 0;
    std::uint16_t hello_seq = 0;
    std::uint16_t heap_seq = 0;
    std::uint16_t task_seq = 0;
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
    std::uint16_t alloc_seq = 0;
    std::uint16_t error_seq = 0;
    std::uint16_t scan_seq = 0;
    bool scan_now = false;
    bool heap_corrupt_reported = false;
#endif
    std::uint32_t flush_cycles = 0;
    bool reset_task_history = false;
    CommandParser parser;

    const TickType_t poll_ticks = pdMS_TO_TICKS(kPollMs) > 0 ? pdMS_TO_TICKS(kPollMs) : 1;
    TickType_t last_flush = xTaskGetTickCount();
    TickType_t last_hello = last_flush;
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
    TickType_t sampling_start = g_sampling_start.load(std::memory_order_acquire);
#else
    TickType_t sampling_start = last_flush;
#endif
    TickType_t last_stats = last_flush;
    TickType_t last_scan = last_flush;
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
    TickType_t last_psram_integrity = last_flush;
#endif

    send_hello(hello_seq++, sampling, analyses);

    for (;;) {
        vTaskDelay(poll_ticks);

        std::uint8_t rx[64];
        for (int reads = 0; reads < 4; ++reads) {
            const int n = transport_read(rx, sizeof(rx));
            if (n <= 0) break;
            parser.feed(rx, static_cast<std::size_t>(n), [&](const Command& cmd) {
                switch (cmd.cmd) {
                    case kCmdStart: {
                        const std::uint16_t rate = clamp_rate(cmd.rate_hz ? cmd.rate_hz : g_default_rate_hz);
                        analyses = cmd.analyses ? (cmd.analyses & kSupportedCaps) : kSupportedCaps;
                        if (g_sampling.load(std::memory_order_acquire)) {
                            g_sampling.store(false, std::memory_order_release);
                            stop_timers();
                            vTaskDelay(2); // let any in-flight ISR exit before clearing tables
                        }
                        g_profiler->clear();
                        g_profiler->set_rate(rate);
                        flush_cycles = 0;
                        const TickType_t started = xTaskGetTickCount();
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
                        {
                            portENTER_CRITICAL(&g_event_mux);
                            g_events.clear();
                            portEXIT_CRITICAL(&g_event_mux);
                        }
                        heap_corrupt_reported = false;
                        g_sampling_start.store(started, std::memory_order_relaxed);
                        g_analyses.store(analyses, std::memory_order_relaxed);
#endif
                        if (analyses & kCapSamples) {
                            configure_timers(rate);
                        }
                        g_sampling.store(true, std::memory_order_release);
                        if (analyses & kCapSamples) {
                            start_timers();
                        }
                        sampling = true;
                        reset_task_history = true;
                        last_flush = started;
                        sampling_start = started;
                        last_stats = started;
                        last_scan = started;
                        send_hello(hello_seq++, sampling, analyses);
                        break;
                    }
                    case kCmdStop: {
                        if (g_sampling.load(std::memory_order_acquire)) {
                            g_sampling.store(false, std::memory_order_release);
                            stop_timers();
                            vTaskDelay(2); // let any in-flight ISR exit before clearing tables
                            g_profiler->clear();
                        }
                        sampling = false;
                        analyses = 0;
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
                        g_analyses.store(0, std::memory_order_release);
                        {
                            portENTER_CRITICAL(&g_event_mux);
                            g_events.clear();
                            portEXIT_CRITICAL(&g_event_mux);
                        }
                        heap_corrupt_reported = false;
#endif
                        flush_cycles = 0;
                        reset_task_history = true;
                        last_hello = xTaskGetTickCount();
                        send_hello(hello_seq++, sampling, analyses);
                        break;
                    }
                    case kCmdScan: {
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
                        scan_now = true;
#endif
                        break;
                    }
                    case kCmdHello: {
                        last_hello = xTaskGetTickCount();
                        send_hello(hello_seq++, sampling, analyses);
                        break;
                    }
                    default:
                        break;
                }
            });
            if (n < static_cast<int>(sizeof(rx))) break;
        }

        const TickType_t now = xTaskGetTickCount();
        if (sampling) {
            if ((analyses & (kCapSamples | kCapAllocs | kCapErrors)) && elapsed_ms(now, last_flush) >= kFlushMs) {
                if (analyses & kCapSamples) flush_samples(flush_cycles);
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
                if (analyses & (kCapAllocs | kCapErrors)) {
                    flush_memcheck(alloc_seq, error_seq, elapsed_ms(now, sampling_start), analyses);
                }
#endif
                last_flush = xTaskGetTickCount();
            }
            if ((analyses & (kCapHeap | kCapTasks | kCapErrors)) && elapsed_ms(now, last_stats) >= kStatsMs) {
                const std::uint32_t t_ms = elapsed_ms(now, sampling_start);
                if (analyses & kCapHeap) send_heap_stats(heap_seq++, t_ms);
                if (analyses & kCapTasks) {
                    send_task_stats(task_seq++, t_ms, reset_task_history);
                    reset_task_history = false;
                }
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
                if (analyses & kCapErrors) {
                    const bool check_psram = elapsed_ms(now, last_psram_integrity) >= kPsramIntegrityMs;
                    check_heap_integrity(error_seq, t_ms, heap_corrupt_reported, check_psram);
                    if (check_psram) last_psram_integrity = now;
                }
#endif
                last_stats = now;
            }
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
            if ((analyses & kCapAllocs) && (scan_now || elapsed_ms(now, last_scan) >= kScanMs)) {
                if (scan_now) { // asked for: twice, so a leak is confirmed at once instead of at the next periodic scan
                    run_leak_scan(scan_seq++, elapsed_ms(now, sampling_start));
                    vTaskDelay(pdMS_TO_TICKS(kScanGapMs));
                }
                run_leak_scan(scan_seq++, elapsed_ms(xTaskGetTickCount(), sampling_start));
                last_scan = xTaskGetTickCount();
            }
            scan_now = false;
#endif
        } else {
            if (elapsed_ms(now, last_hello) >= kHelloMs) {
                send_hello(hello_seq++, sampling, analyses);
                last_hello = xTaskGetTickCount();
            }
        }
    }
}

} // namespace

#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
// No IRAM_ATTR here: esp_heap_caps.h declares both hooks with HEAP_IRAM_ATTR (IRAM, or flash when the heap is placed
// there), and a second section attribute on the definition is rejected (-Werror=attributes) by IDF 6.
extern "C" void esp_heap_trace_alloc_hook(void* ptr, size_t size, uint32_t /*caps*/) {
    if (!ptr) return;
    unsigned core = 0;
    if (!hook_ready(kCapAllocs, core)) return;
    HookGuard guard(g_hook_depth[core]);
    if (!guard.active) return;

    AllocEvent ev{};
    ev.op = 0;
    ev.t_ms = hook_time_ms();
    ev.addr = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ptr));
    ev.size = clamp_u32(size);
    ev.depth = static_cast<std::uint8_t>(capture_backtrace(ev.pcs, kMaxDepth, 0));

    portENTER_CRITICAL(&g_event_mux);
    (void)g_events.push_alloc(ev);
    portEXIT_CRITICAL(&g_event_mux);
}

extern "C" void esp_heap_trace_free_hook(void* ptr) {
    if (!ptr) return;
    unsigned core = 0;
    if (!hook_ready(kCapAllocs, core)) return;
    HookGuard guard(g_hook_depth[core]);
    if (!guard.active) return;

    AllocEvent ev{};
    ev.op = 1;
    ev.t_ms = hook_time_ms();
    ev.addr = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(ptr));
    ev.size = 0;
    ev.depth = 0;

    portENTER_CRITICAL(&g_event_mux);
    (void)g_events.push_alloc(ev);
    portEXIT_CRITICAL(&g_event_mux);
}
#endif

extern "C" bool malgrind_start_agent(std::uint16_t rate_hz, bool start_sampling) {
    static bool started = false; // the agent starts itself; a second call (from user code) must not start it twice
    if (started) return true;
    started = true;

    if (!transport_init()) {
        started = false; // nothing else was set up yet: a later call may retry
        return false;
    }

    const std::uint16_t init_rate = clamp_rate(rate_hz ? rate_hz : kDefaultRateHz);
    g_default_rate_hz = init_rate;
    static Profiler profiler({"ESP32", kArch, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ * 1'000'000u, portNUM_PROCESSORS},
                             init_rate);
    g_profiler = &profiler;
#if defined(CONFIG_MALGRIND_MEMCHECK) && CONFIG_MALGRIND_MEMCHECK
    g_sampling_start.store(xTaskGetTickCount(), std::memory_order_relaxed);
    g_analyses.store(start_sampling ? kSupportedCaps : 0, std::memory_order_relaxed);
    if (heap_caps_register_failed_alloc_callback(on_alloc_failed) != ESP_OK) {
        ESP_LOGE(kTag, "failed-alloc callback registration failed");
    }
#endif
    g_sampling.store(start_sampling, std::memory_order_release);


    static TimerJob jobs[portNUM_PROCESSORS];
    for (unsigned core = 0; core < portNUM_PROCESSORS; ++core) {
        jobs[core] = {core, init_rate, start_sampling};
        if (xTaskCreatePinnedToCore(timer_task, "malgrind_tmr", 3072, &jobs[core], configMAX_PRIORITIES - 1, nullptr,
                                    core) != pdPASS)
            return false;
    }
    while (g_timers_ready.load(std::memory_order_acquire) < portNUM_PROCESSORS) vTaskDelay(1);
    return xTaskCreatePinnedToCore(flusher_task, "malgrind_flush", 4096, nullptr, 1, nullptr, 0) == pdPASS;
}

extern "C" bool malgrind_start(std::uint16_t rate_hz) {
    return malgrind_start_agent(rate_hz, true);
}
