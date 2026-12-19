<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/logo-dark.svg">
    <img src="docs/assets/logo-light.svg" alt="malgrind" width="420">
  </picture>
</p>

<p align="center">
  <b>valgrind for microcontrollers.</b><br>
  A live flamegraph, heap, tasks and leak checks for the firmware running on your board.
</p>

<p align="center">
  <a href="https://github.com/Hombosh-dev/malgrind/releases/latest"><img src="https://img.shields.io/github/v/release/Hombosh-dev/malgrind" alt="Release"></a>
  <a href="https://github.com/Hombosh-dev/malgrind/actions/workflows/ci.yml"><img src="https://github.com/Hombosh-dev/malgrind/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <img src="https://img.shields.io/badge/platform-Linux%20%7C%20macOS%20%7C%20Windows-555" alt="Linux | macOS | Windows">
  <img src="https://img.shields.io/badge/MCU-ESP32%20%7C%20STM32%20%7C%20RP2040-ff7a2f" alt="ESP32 | STM32 | RP2040">
  <a href="LICENSE"><img src="https://img.shields.io/github/license/Hombosh-dev/malgrind" alt="License"></a>
</p>

<p align="center">
  <b>Docs</b>: <a href="docs/user-guide.md">User guide</a> · <a href="docs/cli.md">CLI</a> · <a href="docs/architecture.md">Architecture</a> · <a href="docs/esp32-agent.md">ESP32 agent</a> · <a href="docs/status.md">Status</a>
  &nbsp;|&nbsp; <a href="CHANGELOG.md">Changelog</a>
  &nbsp;|&nbsp; <a href="https://github.com/Hombosh-dev/malgrind/releases/latest">Releases</a>
</p>

malgrind is a desktop profiler for embedded firmware. It adds a small agent to your firmware at build time (your
source files are never touched), flashes the board, and shows where the CPU goes, live, at about 1000 samples a second
per core for about 1.5 % CPU.

![live flamegraph of the ESP32 demo](docs/assets/app-flamegraph.png)

## Install

Download the installer for your system from the [latest release](https://github.com/Hombosh-dev/malgrind/releases/latest):

| System | File |
|---|---|
| Linux (Ubuntu 24.04+) | `malgrind_<version>_amd64.deb`, then `sudo apt install ./malgrind_<version>_amd64.deb` |
| macOS 13.3+ (Apple silicon) | `malgrind_<version>_aarch64.dmg` (not notarized: allow it once in *Privacy & Security*) |
| Windows 10 1809+ / 11 | `malgrind_<version>_x64-setup.exe` |

Each installs the app (`malgrind`) and the terminal tool (`malgrind-cli`). `SHA256SUMS` lists the checksums.

## Quick start

1. Open malgrind and click **+ New project**: drop a PlatformIO folder or an `.elf`, paste a GitHub link, or pick
   *No code, just a board*.
2. Plug in the board and pick its tile.
3. Choose **Build & flash** (adds the agent), **Attach** (the board already runs it) or **Debug probe** (no flashing).

Before the first flash malgrind backs up the whole flash, and **Remove agent...** writes it back byte for byte.

Without the app:

```bash
malgrind-cli devices    # boards and debug probes
malgrind-cli run        # build with the agent, flash, open the live flamegraph in the browser
```

## Features

- **Flamegraph and functions.** Live or replayed, per core, with self and inclusive time and a time series per function.
- **Memory and tasks.** Heap regions (internal RAM, PSRAM) over time and FreeRTOS tasks with CPU %, state and stack
  watermark.
- **Memcheck.** Opt-in leak scans the way valgrind does them (definitely, indirectly, possibly lost), allocation
  failures and heap corruption, each with the allocation stack.
- **Run history.** Every run is kept: reopen, rewind, name, annotate, compare two runs as a differential flamegraph,
  and export to Speedscope, folded stacks, SVG or PNG.
- **Three chips, three systems.** ESP32 (ESP-IDF), STM32 and RP2040, plus any Cortex-M behind an OpenOCD debug probe,
  on Linux, macOS and Windows. [docs/status.md](docs/status.md) lists what was verified on which hardware.
- **Setup from the app.** Installs PlatformIO, grants USB port access on Linux, identifies the chip behind a USB-UART
  bridge.

## Limits

- Sampling is statistical: use a window of 30 s or more for a calm picture.
- Inlined and tail-called functions vanish from stacks; stacks deeper than 16 frames are cut.
- Code in critical sections or high-priority interrupts is attributed to whatever runs next.
- ESP32 projects must use ESP-IDF (`framework = espidf`); a debug probe gives flat PCs only, no call stacks.

More in [docs/esp32-agent.md](docs/esp32-agent.md#limits).

## Contributing

Issues and pull requests are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md) for how to build, test and release, and
[docs/architecture.md](docs/architecture.md) for how to add a chip family.

## Acknowledgements

malgrind is built on [Tauri](https://tauri.app), [Svelte](https://svelte.dev) and [PlatformIO](https://platformio.org).
Prior art studied: [esp32-semihosting-profiler](https://github.com/open-pe/esp32-semihosting-profiler),
[Zephyr perf](https://docs.zephyrproject.org/latest/services/profiling/perf.html),
[orbuculum](https://github.com/orbcode/orbuculum).

## License

[MIT](LICENSE)
