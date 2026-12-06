// Raspberry Pi Pico (RP2040) dual-core demo firmware with distinct leaf kernels on each core:
//   core 0 (setup/loop):
//     run_matrix_stage  -> matrix_mul_loop (~35% wall time)
//     run_dsp_stage     -> sine_table_loop (~45% wall time)
//     idle_sleep_core0                     (~20% wall time)
//   core 1 (setup1/loop1):
//     run_entropy_stage -> prng_fill_loop  (~45% wall time)
//     run_bitops_stage  -> popcount_loop   (~35% wall time)
//     idle_sleep_core1                     (~20% wall time)
//
// Knows nothing about malgrind: the host injects agent/rp2040/inject.py at build time.
// Compare the 5 s `iterations/s` log line between a plain build and an agent build for overhead.

#include <Arduino.h>

#include <cstdint>
#include <cstdio>

namespace {

constexpr std::uint32_t kBaudRate = 115200u;
constexpr std::uint32_t kLogIntervalMs = 5000u;

constexpr std::uint32_t kMatrixWindowMs = 35u;
constexpr std::uint32_t kSineWindowMs = 45u;
constexpr std::uint32_t kPrngWindowMs = 45u;
constexpr std::uint32_t kPopcountWindowMs = 35u;
constexpr std::uint32_t kIdleWindowMs = 20u;

// Quarter-wave fixed-point sine table (32 entries, scaled by 32767) stored in flash.
constexpr std::int16_t kQuarterSine[32] = {
        0,  1607,  3211,  4807,  6392,  7961,  9511, 11038,
    12539, 14009, 15446, 16845, 18204, 19519, 20787, 22005,
    23169, 24278, 25329, 26318, 27244, 28105, 28897, 29621,
    30272, 30851, 31356, 31785, 32137, 32412, 32609, 32727,
};

// Per-core sinks and iteration counters (no cross-core write contention).
volatile std::uint32_t g_sink[2] = {0u, 0u};
volatile std::uint32_t g_iterations[2] = {0u, 0u};

// Core 1 working buffer for PRNG + popcount stages (256 B).
std::uint32_t g_prng_words[64]{};

inline std::int16_t lut_sine(std::uint8_t phase) noexcept {
    const std::uint8_t quadrant = phase >> 5;
    const std::uint8_t idx = phase & 31u;
    std::int16_t val = 0;
    if ((quadrant & 1u) == 0u) {
        val = kQuarterSine[idx];
    } else {
        val = kQuarterSine[31u - idx];
    }
    return (quadrant & 2u) != 0u ? static_cast<std::int16_t>(-val) : val;
}

// ---- Core 0 leaf kernels -------------------------------------------------------------------

[[gnu::noinline]] void matrix_mul_loop(std::uint32_t window_ms) {
    const std::uint32_t start = millis();
    std::int32_t a[4][4] = {
        {1, 2, 3, 4},
        {5, 6, 7, 8},
        {9, 10, 11, 12},
        {13, 14, 15, 16},
    };
    std::int32_t b[4][4] = {
        {16, 15, 14, 13},
        {12, 11, 10, 9},
        {8, 7, 6, 5},
        {4, 3, 2, 1},
    };
    std::int32_t c[4][4]{};

    while (static_cast<std::uint32_t>(millis() - start) < window_ms) {
        std::int32_t trace = 0;
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 4; ++j) {
                std::int32_t sum = 0;
                for (int k = 0; k < 4; ++k) {
                    sum += a[i][k] * b[k][j];
                }
                c[i][j] = sum;
            }
            trace += c[i][i];
        }
        a[0][0] = (a[0][0] + 1) & 0xFF;
        g_sink[0] = g_sink[0] + static_cast<std::uint32_t>(trace);
        g_iterations[0] = g_iterations[0] + 64u;
    }
}

[[gnu::noinline]] void sine_table_loop(std::uint32_t window_ms) {
    const std::uint32_t start = millis();
    std::uint8_t phase = static_cast<std::uint8_t>(g_sink[0] & 0x7Fu);
    while (static_cast<std::uint32_t>(millis() - start) < window_ms) {
        std::int32_t energy = 0;
        for (int i = 0; i < 64; ++i) {
            const std::int32_t s = lut_sine(phase);
            const std::int32_t c = lut_sine(static_cast<std::uint8_t>((phase + 32u) & 0x7Fu));
            energy += (s * s + c * c) >> 14;
            phase = static_cast<std::uint8_t>((phase + 3u) & 0x7Fu);
        }
        g_sink[0] = g_sink[0] ^ static_cast<std::uint32_t>(energy);
        g_iterations[0] = g_iterations[0] + 64u;
    }
}

[[gnu::noinline]] void idle_sleep_core0(std::uint32_t window_ms) {
    delay(window_ms);
}

// ---- Core 0 mid-level callers --------------------------------------------------------------

[[gnu::noinline]] void run_matrix_stage() {
    matrix_mul_loop(kMatrixWindowMs);
}

[[gnu::noinline]] void run_dsp_stage() {
    sine_table_loop(kSineWindowMs);
}

// ---- Core 1 leaf kernels -------------------------------------------------------------------

[[gnu::noinline]] void prng_fill_loop(std::uint32_t window_ms) {
    const std::uint32_t start = millis();
    std::uint32_t x = 0xA341316Cu ^ g_sink[1];
    if (x == 0u) x = 0x2468ACE1u;

    while (static_cast<std::uint32_t>(millis() - start) < window_ms) {
        std::uint32_t checksum = 0u;
        for (std::size_t i = 0; i < 64u; ++i) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            g_prng_words[i] = x;
            checksum ^= x;
        }
        g_sink[1] = g_sink[1] + checksum;
        g_iterations[1] = g_iterations[1] + 64u;
    }
}

[[gnu::noinline]] void popcount_loop(std::uint32_t window_ms) {
    const std::uint32_t start = millis();
    while (static_cast<std::uint32_t>(millis() - start) < window_ms) {
        std::uint32_t total_bits = 0u;
        for (std::size_t i = 0; i < 64u; ++i) {
            std::uint32_t v = g_prng_words[i];
            v = v - ((v >> 1) & 0x55555555u);
            v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
            total_bits += (((v + (v >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24;
        }
        g_sink[1] = g_sink[1] ^ total_bits;
        g_iterations[1] = g_iterations[1] + 64u;
    }
}

[[gnu::noinline]] void idle_sleep_core1(std::uint32_t window_ms) {
    delay(window_ms);
}

// ---- Core 1 mid-level callers --------------------------------------------------------------

[[gnu::noinline]] void run_entropy_stage() {
    prng_fill_loop(kPrngWindowMs);
}

[[gnu::noinline]] void run_bitops_stage() {
    popcount_loop(kPopcountWindowMs);
}

std::uint32_t g_last_log_ms = 0u;
std::uint32_t g_last_iters[2] = {0u, 0u};

void maybe_log_throughput() noexcept {
    const std::uint32_t now = millis();
    const std::uint32_t elapsed = static_cast<std::uint32_t>(now - g_last_log_ms);
    if (elapsed < kLogIntervalMs) return;

    const std::uint32_t c0 = g_iterations[0];
    const std::uint32_t c1 = g_iterations[1];
    const std::uint32_t secs = elapsed / 1000u;
    const std::uint32_t r0 = secs > 0u ? static_cast<std::uint32_t>(c0 - g_last_iters[0]) / secs : 0u;
    const std::uint32_t r1 = secs > 0u ? static_cast<std::uint32_t>(c1 - g_last_iters[1]) / secs : 0u;

    char line[96];
#if defined(MALGRIND_DEMO_PLAIN)
    std::snprintf(line, sizeof(line), "demo[plain]: iterations/s core0=%lu core1=%lu\r\n",
                  static_cast<unsigned long>(r0), static_cast<unsigned long>(r1));
#else
    std::snprintf(line, sizeof(line), "demo: iterations/s core0=%lu core1=%lu\r\n",
                  static_cast<unsigned long>(r0), static_cast<unsigned long>(r1));
#endif
    if (Serial) {
        Serial.print(line);
    }

    g_last_log_ms = now;
    g_last_iters[0] = c0;
    g_last_iters[1] = c1;
}

} // namespace

// Core 0 entry points
void setup() {
    Serial.begin(kBaudRate);
    g_last_log_ms = millis();
    g_last_iters[0] = g_iterations[0];
    g_last_iters[1] = g_iterations[1];
}

void loop() {
    run_matrix_stage();
    run_dsp_stage();
    idle_sleep_core0(kIdleWindowMs);
    maybe_log_throughput();
}

// Core 1 entry points (automatically started by Earle Philhower arduino-pico)
void setup1() {
    for (std::size_t i = 0; i < 64u; ++i) {
        g_prng_words[i] = static_cast<std::uint32_t>(0x9E3779B9u * (i + 1u));
    }
}

void loop1() {
    run_entropy_stage();
    run_bitops_stage();
    idle_sleep_core1(kIdleWindowMs);
}
