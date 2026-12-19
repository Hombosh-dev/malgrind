# Changelog

## 1.0.0 (2026-12-19)

First stable release.

- Live profiling on ESP32 (ESP-IDF), STM32 and RP2040, and flat PC sampling through OpenOCD debug probes, verified on
  real boards (ESP32-D0WD-V3, STM32F411E-Discovery, Raspberry Pi Pico).
- Desktop app for Linux (`.deb`), macOS (`.dmg`) and Windows (`.exe`), verified on physical machines.
- Flamegraph, functions with time series, heap regions, FreeRTOS tasks, memcheck (leaks, allocation failures, heap
  corruption), run history with notes, differential compare and export.
- Safe flash: a full flash backup before the agent goes on, and **Remove agent...** to restore it.
- Docs split out of the README into [`docs/`](docs/) and [CONTRIBUTING.md](CONTRIBUTING.md).

Earlier versions (0.1.0 to 0.7.7) are listed on the [Releases](https://github.com/Hombosh-dev/malgrind/releases) page.
