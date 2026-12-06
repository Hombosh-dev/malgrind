// STM32 demo firmware: a small sensor/DSP pipeline with distinct leaf kernels so depth-2
// Cortex-M flamegraphs show clear caller -> leaf stacks:
//   process_sensor_block -> adc_sample_loop    (~20% wall time)
//   filter_stage         -> fir_mac_loop       (~40% wall time)
//   checksum_stage       -> crc32_compute_loop (~20% wall time)
//   idle_sleep                                 (~20% wall time)
//
// Builds unchanged for both STM32duino (Arduino) and STM32Cube (HAL) via #if defined(ARDUINO).
// Static RAM footprint stays under 512 B so it fits comfortably on a 20 KiB SRAM Bluepill F103.
// Knows nothing about malgrind: the host injects agent/stm32/inject.py at build time.
// Compare the 5 s `iterations/s` log line between a plain build and an agent build for overhead.

#include <cstdint>
#include <cstdio>
#include <cstring>

#if defined(ARDUINO)
#include <Arduino.h>
#else
#if __has_include("stm32f4xx_hal.h")
#include "stm32f4xx_hal.h"
#elif __has_include("stm32f1xx_hal.h")
#include "stm32f1xx_hal.h"
#elif __has_include("stm32l4xx_hal.h")
#include "stm32l4xx_hal.h"
#elif __has_include("stm32g4xx_hal.h")
#include "stm32g4xx_hal.h"
#else
#error "Unsupported STM32Cube HAL family header"
#endif

// Exported with C linkage so agent/stm32/autostart.cpp auto-discovers USART2 on STM32Cube builds.
extern "C" {
UART_HandleTypeDef huart2{};

void SysTick_Handler(void) {
    HAL_IncTick();
}
}
#endif

namespace {

constexpr std::uint32_t kBaudRate = 115200u;
constexpr std::uint32_t kLogIntervalMs = 5000u;
constexpr std::uint32_t kAdcWindowMs = 20u;
constexpr std::uint32_t kFirWindowMs = 40u;
constexpr std::uint32_t kCrcWindowMs = 20u;
constexpr std::uint32_t kIdleWindowMs = 20u;

constexpr std::size_t kBlockSamples = 64u;
constexpr std::size_t kFirTaps = 16u;

// Symmetric 16-tap low-pass FIR coefficients (Q15-ish integer weights, stored in flash).
constexpr std::int16_t kFirCoeffs[kFirTaps] = {
    -12, 18, 64, 142, 240, 342, 428, 478,
    478, 428, 342, 240, 142, 64, 18, -12,
};

std::int16_t g_adc_buf[kBlockSamples]{};
std::uint8_t g_crc_buf[kBlockSamples]{};
volatile std::uint32_t g_sink = 0u;
volatile std::uint32_t g_iterations = 0u;

inline std::uint32_t now_ms() noexcept {
#if defined(ARDUINO)
    return static_cast<std::uint32_t>(millis());
#else
    return static_cast<std::uint32_t>(HAL_GetTick());
#endif
}

inline void log_write(const char* text) noexcept {
#if defined(ARDUINO)
    Serial.print(text);
#else
    const std::size_t len = std::strlen(text);
    if (len > 0u) {
        HAL_UART_Transmit(&huart2, reinterpret_cast<uint8_t*>(const_cast<char*>(text)),
                          static_cast<uint16_t>(len), 100u);
    }
#endif
}

// ---- Leaf kernels (noinline + volatile sinks so the optimizer keeps them intact) -----------

[[gnu::noinline]] void adc_sample_loop(std::uint32_t window_ms) {
    const std::uint32_t start = now_ms();
    std::uint32_t state = 0x12345678u ^ g_sink;
    while (static_cast<std::uint32_t>(now_ms() - start) < window_ms) {
        std::int32_t accum = 0;
        for (std::size_t i = 0; i < kBlockSamples; ++i) {
            state = state * 1664525u + 1013904223u;
            const std::int16_t sample = static_cast<std::int16_t>((state >> 20) - 2048u);
            g_adc_buf[i] = sample;
            accum += sample;
        }
        g_sink = g_sink + static_cast<std::uint32_t>(accum);
        g_iterations = g_iterations + kBlockSamples;
    }
}

[[gnu::noinline]] void fir_mac_loop(std::uint32_t window_ms) {
    const std::uint32_t start = now_ms();
    while (static_cast<std::uint32_t>(now_ms() - start) < window_ms) {
        std::int32_t acc_total = 0;
        for (std::size_t n = kFirTaps - 1u; n < kBlockSamples; ++n) {
            std::int32_t mac = 0;
            for (std::size_t k = 0; k < kFirTaps; ++k) {
                mac += static_cast<std::int32_t>(g_adc_buf[n - k]) *
                       static_cast<std::int32_t>(kFirCoeffs[k]);
            }
            const std::int32_t scaled = mac >> 11;
            g_crc_buf[n] = static_cast<std::uint8_t>(scaled & 0xFF);
            acc_total += scaled;
        }
        g_sink = g_sink ^ static_cast<std::uint32_t>(acc_total);
        g_iterations = g_iterations + (kBlockSamples - kFirTaps + 1u);
    }
}

[[gnu::noinline]] void crc32_compute_loop(std::uint32_t window_ms) {
    const std::uint32_t start = now_ms();
    while (static_cast<std::uint32_t>(now_ms() - start) < window_ms) {
        std::uint32_t crc = 0xFFFFFFFFu;
        for (std::size_t i = 0; i < kBlockSamples; ++i) {
            crc ^= static_cast<std::uint32_t>(g_crc_buf[i]);
            for (int bit = 0; bit < 8; ++bit) {
                const std::uint32_t mask = static_cast<std::uint32_t>(-(static_cast<std::int32_t>(crc & 1u)));
                crc = (crc >> 1) ^ (0xEDB88320u & mask);
            }
        }
        g_sink = g_sink + ~crc;
        g_iterations = g_iterations + kBlockSamples;
    }
}

[[gnu::noinline]] void idle_sleep(std::uint32_t window_ms) {
#if defined(ARDUINO)
    delay(window_ms);
#else
    const std::uint32_t start = HAL_GetTick();
    while (static_cast<std::uint32_t>(HAL_GetTick() - start) < window_ms) {
        __WFI();
    }
#endif
}

// ---- Mid-level callers (visible as parent frames in depth-2 Cortex-M stacks) ---------------

[[gnu::noinline]] void process_sensor_block() {
    adc_sample_loop(kAdcWindowMs);
}

[[gnu::noinline]] void filter_stage() {
    fir_mac_loop(kFirWindowMs);
}

[[gnu::noinline]] void checksum_stage() {
    crc32_compute_loop(kCrcWindowMs);
}

void maybe_log_throughput(std::uint32_t& last_log_ms, std::uint32_t& last_iters) noexcept {
    const std::uint32_t now = now_ms();
    const std::uint32_t elapsed = static_cast<std::uint32_t>(now - last_log_ms);
    if (elapsed < kLogIntervalMs) return;

    const std::uint32_t cur_iters = g_iterations;
    const std::uint32_t delta_iters = static_cast<std::uint32_t>(cur_iters - last_iters);
    const std::uint32_t secs = elapsed / 1000u;
    const std::uint32_t iters_per_sec = secs > 0u ? (delta_iters / secs) : delta_iters;

    char line[64];
    std::snprintf(line, sizeof(line), "demo: iterations/s=%lu\r\n",
                  static_cast<unsigned long>(iters_per_sec));
    log_write(line);

    last_log_ms = now;
    last_iters = cur_iters;
}

#if !defined(ARDUINO)
void system_clock_config() {
#if defined(STM32F401xE) || defined(STM32F411xE)
    __HAL_RCC_PWR_CLK_ENABLE();
    __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE2);

    RCC_OscInitTypeDef osc{};
    osc.OscillatorType = RCC_OSCILLATORTYPE_HSI;
    osc.HSIState = RCC_HSI_ON;
    osc.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
    osc.PLL.PLLState = RCC_PLL_ON;
    osc.PLL.PLLSource = RCC_PLLSOURCE_HSI;
    osc.PLL.PLLM = 16u;
    osc.PLL.PLLN = 336u;
    osc.PLL.PLLP = RCC_PLLP_DIV4; // 84 MHz SYSCLK from 16 MHz HSI
    osc.PLL.PLLQ = 7u;
    if (HAL_RCC_OscConfig(&osc) != HAL_OK) {
        return;
    }

    RCC_ClkInitTypeDef clk{};
    clk.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    clk.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
    clk.AHBCLKDivider = RCC_SYSCLK_DIV1;
    clk.APB1CLKDivider = RCC_HCLK_DIV2; // 42 MHz
    clk.APB2CLKDivider = RCC_HCLK_DIV1; // 84 MHz
    HAL_RCC_ClockConfig(&clk, FLASH_LATENCY_2);
#endif
}

void init_usart2_vcp() {
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_USART2_CLK_ENABLE();

    GPIO_InitTypeDef gpio{};
    gpio.Pin = GPIO_PIN_2 | GPIO_PIN_3;
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
#if defined(GPIO_AF7_USART2)
    gpio.Alternate = GPIO_AF7_USART2;
#endif
    HAL_GPIO_Init(GPIOA, &gpio);

    huart2.Instance = USART2;
    huart2.Init.BaudRate = kBaudRate;
    huart2.Init.WordLength = UART_WORDLENGTH_8B;
    huart2.Init.StopBits = UART_STOPBITS_1;
    huart2.Init.Parity = UART_PARITY_NONE;
    huart2.Init.Mode = UART_MODE_TX_RX;
    huart2.Init.HwFlowCtl = UART_HWCONTROL_NONE;
    huart2.Init.OverSampling = UART_OVERSAMPLING_16;
    HAL_UART_Init(&huart2);
}
#endif

} // namespace

#if defined(ARDUINO)

static std::uint32_t g_last_log_ms = 0u;
static std::uint32_t g_last_iters = 0u;

void setup() {
    Serial.begin(kBaudRate);
    g_last_log_ms = now_ms();
    g_last_iters = g_iterations;
}

void loop() {
    process_sensor_block();
    filter_stage();
    checksum_stage();
    idle_sleep(kIdleWindowMs);
    maybe_log_throughput(g_last_log_ms, g_last_iters);
}

#else

int main() {
    HAL_Init();
    system_clock_config();
    init_usart2_vcp();

    std::uint32_t last_log_ms = now_ms();
    std::uint32_t last_iters = g_iterations;

    for (;;) {
        process_sensor_block();
        filter_stage();
        checksum_stage();
        idle_sleep(kIdleWindowMs);
        maybe_log_throughput(last_log_ms, last_iters);
    }
}

#endif
