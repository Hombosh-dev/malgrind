#pragma once

// Freestanding Cortex-M port (ARMv6-M / ARMv7-M / ARMv8-M, no vendor SDK, no RTOS, no heap).
//
// Stack capture rationale (leaf + LR, depth 2):
//   On ARM Thumb, compilers do not maintain a uniform frame pointer across optimization levels:
//   -fomit-frame-pointer is default at -O1/-O2/-Os, GCC Thumb uses r7 while AAPCS/Clang may use
//   r11, and -mapcs-frame is unsupported/unreliable for Thumb. Walking raw stack words from a
//   ~1 kHz sampling ISR without DWARF .ARM.exidx tables risks HardFaults on arbitrary registers,
//   while full .ARM.exidx unwinding inside an ISR is too slow for Cortex-M0+/M3/M4.
//   Instead, hardware exception stacking places the exact interrupted PC and LR in the 8-word
//   ExceptionFrame on MSP or PSP, providing deterministic O(1) depth-2 attribution (leaf +
//   immediate caller, filtering out ARM EXC_RETURN 0xFxxxxxxx sentinels).

#include "malgrind/leakscan.hpp"
#include "malgrind/profiler.hpp"

#include <cstddef>
#include <cstdint>

namespace malgrind::platform {

// Hardware-stacked Cortex-M basic exception frame (MSP or PSP, 8 words = 32 bytes).
struct ExceptionFrame {
    std::uint32_t r0, r1, r2, r3, r12, lr, pc, xpsr;
};

static_assert(sizeof(ExceptionFrame) == 32, "Cortex-M ExceptionFrame must be 8 words");

struct CortexMConfig {
    const char* target_name = "cortexm";
    std::uint32_t cpu_hz = 0;
    std::uint16_t rate_hz = 997;
    bool start_sampling = true;
    std::uint8_t num_cores = 1;
    // True for Cortex-M3/M4/M7/M33 (uses DWT->CYCCNT when cycle_counter is nullptr).
    // False for Cortex-M0/M0+ (cycle_counter reads a 1 us hardware timer, scaled using cpu_hz).
    bool has_dwt_cyccnt = true;

    void* ctx = nullptr;
    void (*write_bytes)(void* ctx, const std::uint8_t* data, std::size_t len) = nullptr;
    std::size_t (*read_bytes)(void* ctx, std::uint8_t* dst, std::size_t cap) = nullptr;
    std::uint32_t (*cycle_counter)(void* ctx) = nullptr;
    std::uint32_t (*millis)(void* ctx) = nullptr;
    void (*on_state_change)(void* ctx, bool sampling, std::uint16_t rate_hz) = nullptr;
    malgrind::Arch arch = malgrind::Arch::ArmV7M;
    std::uint16_t tick_hz = 1000;
    std::size_t (*heap_stats)(void* ctx, malgrind::HeapRegion* out, std::size_t max_n) = nullptr;
    void (*settle)(void* ctx) = nullptr;
    void (*on_scan)(void* ctx) = nullptr;

    // Optional memcheck callbacks (used when built with MALGRIND_MEMCHECK=1).
    std::uint32_t (*lock)(void* ctx) = nullptr;
    void (*unlock)(void* ctx, std::uint32_t token) = nullptr;
    std::size_t (*collect_roots)(void* ctx, malgrind::ScanRange* out, std::size_t max_n) = nullptr;
    std::uint32_t (*time_us)(void* ctx) = nullptr;
    bool (*in_isr)(void* ctx) = nullptr;
};

// ---- SysTick vector hook -----------------------------------------------------------------------------------
//
// `--wrap=<SysTick handler>` only redirects *undefined* references. Most Cortex-M startup files define the vector
// table and a weak alias of the handler in the same object, so the table keeps pointing at the original handler
// and the agent never runs. The hook therefore patches vector slot 15 itself (copying a flash-resident table into
// RAM first) and reports which handler the agent trampoline must chain to afterwards.
enum class SystickHookStatus : std::uint8_t {
    Hooked,        // slot 15 now points at `wrap_fn`
    AlreadyHooked, // slot 15 already pointed at `wrap_fn` (e.g. `--wrap` did work); nothing written
    TableTooLarge, // flash table has more entries than the RAM copy can hold; nothing written
    BadTable,      // RAM copy buffer misaligned for the table size (or no hardware); nothing written
};

// Memory/register access seams: raw volatile accesses on the target, fakes in host tests (addresses are 32-bit
// target addresses, independent of the host pointer size).
struct SystickHookEnv {
    void* ctx = nullptr;
    std::uint32_t (*read32)(void* ctx, std::uint32_t addr) = nullptr;
    void (*write32)(void* ctx, std::uint32_t addr, std::uint32_t value) = nullptr;
    std::uint16_t (*read16)(void* ctx, std::uint32_t addr) = nullptr;
    void (*set_vtor)(void* ctx, std::uint32_t table_addr) = nullptr;
    std::uint32_t vtor = 0;         // current SCB->VTOR
    std::uint32_t irq_lines = 0;    // external interrupt lines (NVIC ICTR: 32 * (INTLINESNUM + 1))
    std::uint32_t copy_addr = 0;    // RAM buffer for a copied table; aligned to pow2 >= 4 * entries, min 128 B
    std::uint32_t copy_entries = 0; // capacity of that buffer, in 32-bit entries
};

// Installs `wrap_fn` into vector slot 15. `*next_out` receives the handler the trampoline must tail-call: the
// previous slot owner (or `real_fn` when the slot already pointed at `wrap_fn`), replaced by `noop_fn` when that
// handler is a core-locking default (`bkpt #0` / `b .`). Must run with interrupts masked.
SystickHookStatus systick_hook_install(const SystickHookEnv& env, std::uint32_t wrap_fn, std::uint32_t noop_fn,
                                       std::uint32_t real_fn, std::uint32_t* next_out) noexcept;

} // namespace malgrind::platform

using malgrind::platform::CortexMConfig;
using malgrind::platform::ExceptionFrame;

extern "C" {

// Initializes (or re-initializes) the Cortex-M profiler agent. Returns false if config is invalid.
bool malgrind_cortexm_init(const malgrind::platform::CortexMConfig& cfg) noexcept;

// Updates the reported CPU clock frequency (e.g. after boot PLL lock) without resetting sampling state,
// requested rate, active analyses, or buffered samples.
void malgrind_cortexm_set_cpu_hz(std::uint32_t cpu_hz) noexcept;

// Records one depth-2 sample from the hardware exception frame on `core_id`.
// Safe no-op if uninitialized, sleeping/paused, or `frame == nullptr`.
void malgrind_cortexm_sample_isr(std::uint8_t core_id, const malgrind::platform::ExceptionFrame* frame) noexcept;

// True while `malgrind_cortexm_sample_isr` is executing on `core_id`.
bool malgrind_cortexm_in_isr(std::uint8_t core_id) noexcept;

// Cooperative poll: reads RX commands, emits HELLO beacons, periodic heap stats,
// and flushes buffered sample frames (250 ms).
void malgrind_cortexm_poll() noexcept;

// Target glue for `systick_hook_install`: reads SCB->VTOR / NVIC ICTR, supplies a static 512 B RAM table and
// masks interrupts around the patch. Returns BadTable off-target.
malgrind::platform::SystickHookStatus malgrind_cortexm_install_systick_hook(std::uint32_t wrap_fn, std::uint32_t noop_fn,
                                                                            std::uint32_t real_fn,
                                                                            std::uint32_t* next_out) noexcept;

#ifdef MALGRIND_MEMCHECK
void malgrind_cortexm_record_alloc(std::uintptr_t addr, std::size_t size, std::uint32_t ret_pc) noexcept;
void malgrind_cortexm_record_free(std::uintptr_t addr) noexcept;
void malgrind_cortexm_record_error(std::uint8_t code, std::uint32_t arg, std::uint32_t ret_pc) noexcept;
void malgrind_cortexm_scratch_span(std::uintptr_t* begin, std::uintptr_t* end) noexcept;
#endif

} // extern "C"

namespace malgrind::platform {

using ::malgrind_cortexm_in_isr;
using ::malgrind_cortexm_init;
using ::malgrind_cortexm_poll;
using ::malgrind_cortexm_sample_isr;
using ::malgrind_cortexm_set_cpu_hz;
#ifdef MALGRIND_MEMCHECK
using ::malgrind_cortexm_record_alloc;
using ::malgrind_cortexm_record_error;
using ::malgrind_cortexm_record_free;
using ::malgrind_cortexm_scratch_span;
#endif

} // namespace malgrind::platform

#if defined(__arm__) || defined(__thumb__)

#define MALGRIND_CORTEXM_STR_INNER(x) #x
#define MALGRIND_CORTEXM_STR(x) MALGRIND_CORTEXM_STR_INNER(x)

// Defines a naked Cortex-M exception handler using Thumb-1-compatible instructions only
// (M0/M0+ safe: uses `tst r1, r0; bne ...` rather than Thumb-2-only `ite`) that extracts the
// hardware-stacked ExceptionFrame* from MSP (EXC_RETURN bit 2 == 0) or PSP (bit 2 == 1)
// before any compiler prologue modifies SP or LR, then calls `target_fn(core_id, frame)`.
// `target_fn` must have C linkage (`extern "C"`).
#define MALGRIND_CORTEXM_DEFINE_ISR(isr_name, core_id, target_fn)                                \
    extern "C" [[gnu::naked]] void isr_name() noexcept {                                         \
        __asm__ volatile(                                                                        \
            ".syntax unified\n"                                                                  \
            "mov r0, lr\n"                                                                       \
            "movs r1, #4\n"                                                                      \
            "tst r1, r0\n"                                                                       \
            "bne 1f\n"                                                                           \
            "mrs r1, msp\n"                                                                      \
            "b 2f\n"                                                                             \
            "1:\n"                                                                               \
            "mrs r1, psp\n"                                                                      \
            "2:\n"                                                                               \
            "push {r4, lr}\n"                                                                    \
            "movs r0, #" MALGRIND_CORTEXM_STR(core_id) "\n"                                      \
            "bl " MALGRIND_CORTEXM_STR(target_fn) "\n"                                           \
            "pop {r4, pc}\n");                                                                   \
    }

// Ready-to-use naked SysTick/timer ISR trampoline for core 0 calling `malgrind_cortexm_sample_isr`.
// Uses Thumb-1-compatible instructions only so it compiles on M0/M0+ as well as M3/M4/M7/M33.
extern "C" [[gnu::naked]] inline void malgrind_cortexm_systick_isr() noexcept {
    __asm__ volatile(
        ".syntax unified\n"
        "mov r0, lr\n"
        "movs r1, #4\n"
        "tst r1, r0\n"
        "bne 1f\n"
        "mrs r1, msp\n"
        "b 2f\n"
        "1:\n"
        "mrs r1, psp\n"
        "2:\n"
        "push {r4, lr}\n"
        "movs r0, #0\n"
        "bl malgrind_cortexm_sample_isr\n"
        "pop {r4, pc}\n");
}

#endif // defined(__arm__) || defined(__thumb__)
