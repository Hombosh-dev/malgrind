# Architecture

```
 your MCU + agent                           malgrind-cli (C++20 engine)                       malgrind (app)
 timer ISR / hooks -> unwind ->  UART/USB   decode v1/v2 frames + CRC -> addr2line ->       Tauri window,
 aggregate stacks, heap, tasks --------->   aggregate, series, memcheck, diff, export ----> TypeScript UI:
 & alloc events on the chip   <---------    build/flash via PlatformIO, device store  JSON  flamegraph, functions,
                               (configurable)                                         lines memory, tasks, memcheck, diff
```

- The **agent** is a small piece of C++ in your firmware. malgrind adds it **at build time**; your source files are never
  touched. It samples where the CPU is about 1000 times a second per core, costing about 1.5 % CPU.
- **`malgrind-cli`** is the engine: OS abstraction (`host/src/os/`), chip families (`host/src/families/`), serial/byte
  sources, PlatformIO orchestration, symbolizer, analyzers, diff/export, and run store. The app spawns it as
  `malgrind-cli serve`; in a terminal it is a tool of its own ([cli.md](cli.md)).
- The **app** (Tauri: a thin Rust shell and a Svelte/TypeScript UI) only draws what the engine computes.

## Layout

```
core/                         freestanding C++20 agent core: stack table, double buffer, v1/v2 wire encoders,
                              command parser, fixed-capacity event queues (+ tests/)
platforms/                    target ports: host (Linux SIGALRM), esp32 (ESP-IDF), cortexm (ARMv6-M/v7-M/v8-M)
agent/                        per-family build injection + family.json: esp32, stm32, rp2040
apps/host_runner/             demo Linux workload that profiles itself
firmware/                    demo/test projects (esp32, esp32_leaks, stm32, rp2040) — know nothing about malgrind
docs/                         user guide, CLI, architecture, status, test scenarios and hardware checklists
host/                         malgrind-cli engine (+ tests/):
  src/os/                       OS backends for Linux, macOS, and Windows (paths, process, serial, ports, usb, access, console, socket, tools)
  src/families/                 chip-family abstraction, registry, Esp32Family, Stm32Family, Rp2040Family
  src/                          wire decoder, ByteSource, OpenOCD runner & source, probe_config, symbolizer, analyzers, diff/export, store, sessions, PlatformIO, serve, CLI
app/                          desktop app: Tauri shell (src-tauri/), sidecar build script (scripts/), and Svelte/TypeScript UI (src/)
scripts/                      check-portability.mjs, cpp-share.mjs, version.mjs (+ node:test suites)
```

Measured C++ share: **`74.1% (17639 / 23816 lines)`** (from `node scripts/cpp-share.mjs` across `core`, `host`, `platforms`,
`agent`, `apps`, `app/src`, and `app/src-tauri/src`, excluding generated, vendored, and test files); the TypeScript UI only draws.

Prior art studied: [esp32-semihosting-profiler](https://github.com/open-pe/esp32-semihosting-profiler),
[Zephyr perf](https://docs.zephyrproject.org/latest/services/profiling/perf.html),
[orbuculum](https://github.com/orbcode/orbuculum).

## Adding a family

The core and host core know nothing about specific chips or OS APIs. Adding support for a new MCU family takes three pieces:

1. **Target port (`platforms/<id>/`):**
   - Start a periodic timer on every core; in its ISR unwind the stack (innermost frame first) and call
     `Profiler::record(core, pcs, n, isr_cycles)`. Mark ISR-executed code with `MALGRIND_ISR`.
   - Periodically call `Profiler::flush(write, settle, last_flush_cycles)` (`write(ptr, len)` sends bytes over UART/CDC,
     `settle()` waits at least one sample period so an in-flight ISR finishes), and fill `TargetInfo` (name, `Arch`, CPU Hz, cores).
   - Optionally emit v2 `HELLO`, `HEAP`, `TASKS`, `ALLOCS`, and `ERROR` frames and parse host `COMMAND` frames via
     `core/include/malgrind/command.hpp`. Wire format: `core/include/malgrind/profiler.hpp`.
2. **Build integration (`agent/<id>/`):**
   - Include `agent/<id>/family.json` (`{"id":"<id>"}`) so runtime agent discovery recognizes the family directory, alongside
     whatever build pre-script and config fragments inject the agent into user projects without modifying user files.
3. **Host adapter (`host/src/families/`):**
   - Implement one subclass of `malgrind::host::Family` (`host/src/families/family.hpp`): `id()`, `name()`, `caps()`,
     `handles_arch()`, `project_problem()`, `agent_baud()`, `agent_commands()`, `addr2line_names()`, and optionally
     `identify()`, `read_flash()`, `write_flash()`, `is_agent_image()`, `extra_symbol_files()`, `family_hint_for_usb()`, and
     `usb_adapter_name()`.
   - Register the instance in `all_families()` inside `host/src/families/registry.cpp`.

Run `node scripts/check-portability.mjs` to enforce the boundaries: OS headers/`#ifdef`s belong only in `host/src/os/`,
and chip/toolchain specifics belong only in `host/src/families/`, `agent/`, and `platforms/` (`scripts/portability-allow.json`
stays `{"os": [], "chip": []}`).
