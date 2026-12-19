# The agent on the ESP32

- Sampling uses one `gptimer` per core (997 Hz by default; prime, so it never aliases with the RTOS tick) and ESP-IDF's own
  `esp_backtrace_*` unwinder. The ISR is IRAM-safe (`CONFIG_GPTIMER_ISR_IRAM_SAFE`).
- It starts itself from a constructor, so your firmware needs no call. malgrind builds with `agent/esp32/inject.py` (a PlatformIO
  pre-script), your `sdkconfig` plus dynamic telemetry configuration generated from `agent/esp32/sdkconfig.agent` (selectable
  UART0/1/2 + TX/RX GPIO + baud or built-in USB-Serial-JTAG, FreeRTOS trace/runtime stats), and
  optionally `agent/esp32/sdkconfig.memcheck` when *Check memory errors* is enabled, all inside `<project>/.pio/malgrind/`.
  The notes in `host/src/families/esp32.hpp` explain why.
- The configured telemetry transport uses an interrupt-driven ring buffer (UART driver with TX ring and non-blocking RX
  polling, or USB-Serial-JTAG with bounded 20 ms write timeouts so disconnected USB never blocks); plain stdout busy-waits
  and would dominate the profile. Console `ESP_LOG` text sharing the same transport still arrives (the engine
  separates it from frames).
- The two innermost frames of every raw stack are the sampler itself. `MALGRIND_ESP32_SKIP=2` removes them; if an IDF update
  changes the interrupt path, extra frames show up at the leaves, adjust the value.
- ROM functions (`0x4000xxxx`) symbolize automatically when PlatformIO has `tool-esp-rom-elfs` installed; otherwise they
  show as raw addresses.

## Measuring overhead

The header shows `overhead = (ISR + flusher cost) / CPU`. The ISR part contains `MALGRIND_ESP32_DISPATCH_CYCLES`
(1400 cycles at 160 MHz) for the interrupt entry and exit that cannot be timed from inside the callback. To recalibrate after an
IDF or clock change, flash the plain firmware and the agent build (same source) and compare the `iterations/s` log line:

```bash
cd firmware/esp32
pio run -e esp32dev -t upload --upload-port /dev/ttyUSB0    # plain: no profiler
# agent build: what the app runs (see host/src/families/esp32.hpp), sdkconfig = yours + agent/esp32/sdkconfig.agent
MALGRIND_AGENT_DIR=$PWD/../../agent/esp32 MALGRIND_SDKCONFIG=$PWD/.pio/malgrind/sdkconfig.esp32dev \
PLATFORMIO_EXTRA_SCRIPTS=pre:$PWD/../../agent/esp32/inject.py PLATFORMIO_BUILD_DIR=$PWD/.pio/malgrind/build \
  pio run -e esp32dev -t upload --upload-port /dev/ttyUSB0
```

Adjust the constant until the header's percentage matches `1 - profiled/plain`. Not included: the UART driver's own
interrupts. The rate is `MALGRIND_RATE_HZ` (default 997).

## Limits

- Overhead is small, not zero; it grows linearly with the rate (about 1.5 % per 1000 Hz per core at 160 MHz). Opt-in
  memory-error tracing (`CONFIG_MALGRIND_MEMCHECK`) adds per-allocation backtrace/queue overhead and extra RAM.
- Code inside critical sections, or in interrupts above the timer's priority, is attributed to whatever runs next.
- Inlined and tail-called functions vanish from stacks; stacks deeper than 16 frames are cut.
- Each core needs its own timer; one core cannot sample the other.
- At most 128 distinct stacks per core per flush (250 ms); the rest is counted in `dropped`.
- Under `Check memory errors`, allocation/error ring buffers are fixed-capacity (`EventQueue<256, 16>`); overflows are
  reported via `kErrEventsDropped` rather than blocking or allocating inside hooks.
- Sampling is statistical: a short window holds few workload cycles, so use 30 s or more for a calm picture.
