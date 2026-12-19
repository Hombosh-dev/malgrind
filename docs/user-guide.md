# Using the app

![start screen: projects and runs](assets/app-start.png)

A **project** is what you profile. Its source code is optional, so a board whose firmware nobody has can still be attached to.

- **First start:** a big **+ New project**. Later it sits on top of the start screen, and under it two tabs list your
  **Projects** (each with its runs) and all **Runs**. Click a project to open it, a run to replay it; `Edit` renames a project
  or opens a run's inline **Name** and **Notes** editor (runs with notes show a `Note:` preview); `Del` deletes.
- **Run sizes:** each run row displays its on-disk size (`frames.mlg`, `meta.json`, and optional `firmware.elf`). If a live
  run reaches **200 MB** on disk, malgrind shows a dismissible notice (`"this run has reached ... MB on disk"`).
- **Compare / Diff:** in the **Projects** or **Runs** list, select any two runs (`A` baseline and `B` target) and click
  **Compare**. The **Compare runs** screen shows a **Differential flamegraph** (frame widths from `B`; **Red** = grew in `B`,
  **Blue** = shrank in `B`, neutral within +/-0.05%) and a normalized **Functions** table (`A self %`, `B self %`, `Diff self`,
  `A incl %`, `B incl %`, `Diff incl`, sorted by `|Diff self|` by default) aggregated by function name across each run's own ELF,
  with a core filter and **Swap A <-> B**. Compare works even while another run is live.
- **New project:** drop a project folder or `.elf` onto the window (or click *Choose folder...*), paste a **GitHub link**
  (public repositories; shallow-cloned once into malgrind's own folder), or pick **No code, just a board** (optionally with
  its `.elf` for function names). Your own folder is used in place and never changed. A project cloned from GitHub must be
  **trusted** by you before it is built, because building runs the repository's PlatformIO scripts.

## Choosing a board

- **Stable, OS-neutral `device_id`s:** malgrind identifies each serial device by a normalized `device_id` (`usb-<vid>-<pid>-sn-<serial>`
  when the USB adapter reports a serial number, `usb-<vid>-<pid>-at-<location>` from its physical USB socket/bus location
  when there is no serial, or `port-<name>` fallback). Your selection stays stable across USB replugs and OS port
  renumbering (Linux `ttyUSB*`/`ttyACM*`, macOS `/dev/cu.usb*`, Windows `COM*` / `COM10+`).
- **Why some tiles say `"probably"`:** native-USB boards such as Espressif USB-Serial/JTAG (`VID 303a`) carry a chip-specific
  USB ID, so their tile shows a muted **`probably ESP32 (ESP-IDF)`** hint before probing. Generic USB-UART bridges
  (WCH CH340/CH343, Silicon Labs CP210x, FTDI, Prolific PL2303) can sit in front of any MCU, so malgrind **never guesses**
  their chip until probed (either passively listening for a running agent frame, or when you click *Identify chip (resets the board)*).
- **Differentiating identical boards:** each tile shows the USB adapter title, short port name, physical USB location
  (`USB ...`), and adapter serial number (if present). Two identical boards - even serial-less adapters plugged into different
  USB ports - get distinct `device_id`s, and the settings panel names the exact chosen board (`Build & flash on <adapter> | <port/location>`)
  before flashing.
- **Debug probes:** discovered USB probes (ST-Link, SEGGER J-Link, CMSIS-DAP / DAPLink, Raspberry Pi Debug Probe, Olimex,
  FTDI FT2232/FT232H, and built-in USB-JTAG bridges) appear as selectable device tiles for **Debug probe** runs.

## Profiling, settings, notes, and export

- **Profile** (on the project page): pick the **board** or **debug probe**, then **how**:
  - **Attach**: watch firmware that already runs the agent, without flashing or resetting it.
  - **Build & flash**: builds your project with the agent and flashes it, then shows the live profile.
  - **Debug probe**: profile flat PCs over OpenOCD (DWT PCSR on Cortex-M3+ or halt/`reg pc`/resume) without modifying firmware (`probe_run`).
  A card that is not possible says what is missing (for example `"this project has no source code"` or `"choose the chip target config for OpenOCD"`).
- **Run settings, before every run:** choosing Attach, Build & flash, or Debug probe opens a panel with what malgrind detected, all editable:
  the **Project name**, **Run name**, PlatformIO **Environment**, **Sampling rate** (default 997 Hz per core), **Telemetry**
  (per-family transport such as `UART0`/`UART1`/`UART2`/`USB-Serial-JTAG` on ESP32, `auto`/`USART1..6`/`LPUART1` on STM32,
  `USB-CDC`/`UART0`/`UART1` on RP2040; baud rate; custom TX/RX pins where supported; and an optional separate host telemetry serial
  port when flashing over one port and streaming telemetry over another), **Firmware ELF** (function names), **OpenOCD target config**
  (in Debug probe mode, with dynamic suggestions from the active family plus custom `target/*.cfg`),
  **Extra pio arguments**, and **Extra build flags** (`-D...`). When the target family supports it
  (`caps.memcheck`: ESP32, STM32, and RP2040), *Build & flash* also offers **`Check memory errors (slower, more RAM)`**
  (`RunSettings.check_memory`, which builds ESP32 with `CONFIG_MALGRIND_MEMCHECK=y` + `agent/esp32/sdkconfig.memcheck`, or
  STM32/RP2040 with `MALGRIND_MEMCHECK=1`). Under *Advanced* are the two exact
  commands (build, then upload after backup); typing in one replaces the detected line (no shell is used: the line is split into
  words and run as it is, with the agent's environment kept). The panel starts from what the project used last time, *Reset to
  detected* brings the detected values back, and each run keeps the settings it was made with (**Settings** button in the run header).

  ![board tile and method cards](assets/app-profile.png)
- **Safe flash & Remove agent...:** the first time the agent goes onto a board, malgrind reads the board's whole flash into
  `<data_dir>/backups/<board-key>/<time>.bin` (`~/.local/share/malgrind/` on Linux, `~/Library/Application Support/malgrind/`
  on macOS, `%LOCALAPPDATA%\malgrind\` on Windows); if that fails, nothing is flashed. **Remove agent...** (bottom left of a
  live run) writes that backup back byte for byte - even if nobody has the source - or rebuilds your project without the agent.
- **Notes & Export** (in the run header):
  - **Notes** toggles a per-run notes field saved automatically on blur (an accent dot indicates saved notes).
  - **Export v** saves **Folded stacks** (`.folded`, for `flamegraph.pl` / Speedscope), **Speedscope** (`.speedscope.json`,
    one sampled profile per core), **Flamegraph SVG** (`.svg`), or **Flamegraph PNG** (`.png`) (image export is enabled on the
    Flamegraph view when samples are present).

## Views

![functions view](assets/app-functions.png)

The sidebar switches between views (depending on agent capabilities) alongside **Core** and **Window** (`5 s`, `10 s`, `30 s`,
`60 s`, `whole run`) filters, while the bottom scrubber moves through time in both live runs (`Back to live`) and replays (`To the end`):

- **Flamegraph:** smoothed live/replay flamegraph (`blend`, reset when changing core, window, or scrubber position).
- **Functions:** table of self and inclusive CPU % per function; clicking a function sets focus, shows **Called by** /
  **Calls** in the side panel, and adds a **Samples/s** time-series strip for the focused function.
- **Memory** *(when the agent reports `kCapHeap`)*: one time-series chart per heap region (**Internal RAM**, **External PSRAM**,
  **IRAM (exec)**) plotting **Free**, **Min free**, and **Largest block** alongside **Total**.
- **Tasks** *(when the agent reports `kCapTasks`)*: sortable FreeRTOS task table showing **CPU %**, **Priority**, **Core**,
  **State**, and **Min stack free**, highlighting rows with `< 256 B` remaining stack watermark (`[!]`).
- **Memcheck** *(when built with `Check memory errors` / `kCapAllocs | kCapErrors`)*:
  - **Leaks** found like valgrind does: every 5 s the agent scans its RAM (`.data`, `.bss`, external `.bss`/`.noinit` when
    enabled on PSRAM targets, and task/thread stacks are the roots; internal SRAM and optional external PSRAM heaps are
    walked separately) and sends blocks no pointer reaches, along with region bounds and microsecond scan duration
    (`kKindScanMeta`). Rows show a region badge (`internal` / `external` / `iram`), scan time (`took X.X ms`), and
    truncation count if more than 1024 blocks are lost; they are grouped by symbolized
    allocation stack and region and classed **`Definitely lost`** (nothing points at it), **`Indirectly lost`** (only lost blocks point at
    it) or **`Possibly lost`** (only a pointer into the middle of the block was found). A leak is listed once two scans in a
    row agree, so a pointer that is only in a register for an instant is no leak. Blocks that are still reachable are not leaks:
    they are summed in the scan line. Allocations from before profiling started have no stack and are only counted.
    Allocator frames (`malloc`, `_malloc_r`, `heap_caps_*`) are cut from the stacks, so the location is your code. On
    Cortex-M, leak scans run strictly in thread context (`!in_isr()`), never inside `SysTick_Handler`. Limits: dead stack
    slots can keep a block reachable (a missed leak, never a false one); `core/src/leakscan.cpp` uses a 2-band disjoint range
    filter and 256 B stack bitset filter (4.7x–6.3x faster on the host microbenchmark; see `docs/memcheck-bench.md`).
    `firmware/esp32_leaks/` includes leak verification and 100 / 1k / 5k-PSRAM benchmark environments.
    **Scan now** asks the agent for a scan at once.
  - **Errors** list showing allocation failures (`alloc_failed` with requested size and stack), periodic heap corruption
    (`heap_corrupt`; internal heap checked every 1 s and external PSRAM checked every 15 s on ESP32 to avoid comprehensive-poisoning stalls),
    and `stack_overflow` wire events if emitted by a target port.
  - **Dropped events banner:** if target ring buffers overflow during a burst, `kErrEventsDropped` reports the dropped event
    count so incomplete tracking is never silent.

## Compatibility & project limits

- **v1 / v2 compatibility:** the host decodes both wire v1 (`0.4.0`) and wire v2 frames forever; stored v1 runs replay and
  diff cleanly, and existing `<mac>/` backups restore. Agent v2 supports sleep mode (`HELLO` beacon every 1000 ms, ~0 CPU
  overhead until `START`) and defaults `CONFIG_MALGRIND_START_SAMPLING=y` so newly built boards also stream immediately to
  `0.4.0` hosts.
- **ESP32 ROM function names:** when PlatformIO has the `tool-esp-rom-elfs` package installed, `Esp32Family` automatically
  supplies the matching ROM ELF (`0x40000000-0x4006ffff`) to `Symbolizer` so ROM functions resolve to names instead of raw
  `0x4000xxxx` addresses.
- **Project constraints:** ESP32 projects must use the ESP-IDF framework (`framework = espidf`) and a path without spaces
  (PlatformIO's own limit). On Windows, if `%LOCALAPPDATA%` contains spaces or non-ASCII characters, malgrind stores managed
  projects/clones in `<SystemDrive>\.malgrind\projects` (and also checks `<SystemDrive>\.platformio`).

## Setup, done from the app

- **PlatformIO** (for *Build & flash*): when missing, the start screen and board step offer **Install PlatformIO**, which
  creates a Python environment in `~/.platformio/penv` (or `<SystemDrive>\.platformio\penv` on Windows) and installs
  `platformio` from pypi.org without administrator rights. On Windows, Python detection ignores the Microsoft Store
  `WindowsApps\python.exe` stub. The first build downloads your board's toolchain (about 1 GB). Attaching to a board that
  already runs the agent needs no PlatformIO.
- **Permission denied on the USB port** (Linux: you are not in the port's group, `dialout` on Ubuntu): the board's tile
  says so and offers **Grant access...**. One system password prompt (`pkexec`) sets an ACL on the port (working immediately
  until replug) and adds you to the group (holding across replugs after your next login). Without `pkexec`, the tile shows
  the two `sudo` lines.
- **git** is only needed for GitHub links. malgrind tells you if it is missing but does not install it.
