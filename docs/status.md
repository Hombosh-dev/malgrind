# Status

## Platforms

| Platform | Automated Build & Tests | Packaging & Smoke Test | Manual App + Hardware Verification | Notes |
|---|---|---|---|---|
| **Linux** (`x86_64`, Ubuntu 24.04+) | **Verified** (CTest suites, `tsc --noEmit`, script tests, portability / C++-share checks; Vitest & `svelte-check` in CI on Node 22) | **Verified** (`.deb` in `release.yml`) | **Verified** | Tested locally and in CI (`ubuntu-24.04`). |
| **macOS** (`aarch64`, macOS 13.3+) | **Verified in CI** (`macos-latest`) | **Verified** (`.dmg`, `minos 13.3`, ad-hoc signed, CLI + `agent-src` smoke checks) | **Verified on a physical Mac** | IOKit nearest `IOUSBHostDevice` lookup (`ports_macos.cpp`), non-blocking `flock`/`TIOCEXCL`/`IOSSIOSPEED`, Homebrew Python discovery. |
| **Windows** (`x86_64`, Windows 10 1809+ / 11) | **Verified in CI** (`windows-latest`, `/MT` static CRT) | **Verified** (`.exe` NSIS + WebView2 `downloadBootstrapper`, DLL & CLI smoke checks) | **Verified on a physical Windows machine** | Overlapped serial I/O, `COM10+`, `&MI_` USB composition, Job Object child cleanup, non-ASCII profile fallback (`C:\.malgrind\projects`). |

## MCU Families & Modes

| Family / Mode | Engine & Build Support | Automated Tests | Hardware Verification | Notes |
|---|---|---|---|---|
| **ESP32 (ESP-IDF)** (`esp32`, Xtensa / RISC-V) | Implemented (`host/src/families/esp32.cpp`, `agent/esp32/`, `platforms/esp32/`) | **Verified** (`families`, `pio`, `flash`, `devices`, `serve`, `session`, `cli`, `series`, `memcheck`, `settings` pass on Linux) | **Verified on hardware** (ESP32-D0WD-V3) | Configurable `UART0`/`UART1`/`UART2`/pins or `USB-Serial-JTAG`, separate PSRAM heap walk & `.ext_ram` roots (`docs/memcheck-bench.md`). |
| **STM32 (Cortex-M)** (`stm32`, `ArmV7M` / `ArmV6M`) | Implemented (`platforms/cortexm/`, `agent/stm32/`, `host/src/families/stm32.*`, `firmware/stm32/`) | **Verified (host & mocked)** (`cortexm`, `cortexm_memcheck`, `families`, `pio`, `probe_config`, `serve`, `setup` pass on Linux) | **Verified on hardware** (STM32F411E-Discovery, ST-Link V2-A) | A constructor puts the trampoline into slot 15 of a RAM copy of the vector table (`--wrap=SysTick_Handler` alone does nothing: the table and the weak handler share one object), `PRIMASK` ARMv6-M support, 2 KiB non-blocking TX ring, selectable `USART`/`LPUART`, opt-in `_malloc_r`..`_free_r` memcheck, and OpenOCD SWD (`0x08000000`). |
| **RP2040 (Raspberry Pi Pico)** (`rp2040`, `ArmV6M`) | Implemented (`platforms/cortexm/`, `agent/rp2040/`, `host/src/families/rp2040.*`, `firmware/rp2040/`) | **Verified (host & mocked)** (`cortexm`, `cortexm_memcheck`, `families`, `pio`, `boards`, `devices`, `probe_config`, `serve` pass on Linux) | **Verified on hardware** (Raspberry Pi Pico, USB-CDC: ~920-990 samples/s per core) | The same vector-table hook plus `--wrap=exception_set_exclusive_handler` (arduino-pico's `main()` would otherwise panic on the hooked slot) and a per-tick SysTick reload re-assert (so `rp2040.getCycleCount*()` is wrong while profiling), `TIMERAWL` scaling, USB-CDC or UART0/1 with custom pins, opt-in `_malloc_r`..`_free_r` memcheck (`pico_malloc`-safe), and OpenOCD SWD / `picotool` BOOTSEL (`2e8a:000c` stays generic). |
| **Debug probe (OpenOCD / SWD / JTAG)** | Implemented for flat sampling (`openocd`, `openocd_source`, `probe_config`, `ops`/`plan`/`serve` RPCs, selectable UI probe tiles & target `<datalist>`) | **Verified (scripted/mocked)** (`openocd`, `openocd_source`, `probe_config`, `settings`, `serve`, plus UI tests) | **Verified on hardware** (STM32F411E-Discovery via its on-board ST-Link: DWT PCSR sampling with function names; RP2040 needs an SWD-multidrop probe) | SWD transport selection, `capture {}` TCL queries, per-target multi-core `HaltResume`, and timeout socket reset. |

Measurement on the ESP32 (160 MHz, 2 cores, demo firmware): 997 Hz per core = 2000 samples/s, 0 dropped,
about 1.5 % overhead.
