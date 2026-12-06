# Memcheck Reachability Scan Benchmark & Hardware Checklist

## Host Microbenchmark (`core/tests/bench_leakscan.cpp`)

Workload: deterministic synthetic heap split across **2 disjoint address bands** (simulating internal + external memory regions with a 16 MiB gap), >=95% non-pointer payload words, cross-band reachable chains, interior pointers (possible leaks), and definite/indirect leak chains. Compiled with `-O2` (`RelWithDebInfo`).

### Before vs After Optimization

Optimizations applied in `core/src/leakscan.cpp`:
1. Automatic 2-band disjoint address partition (largest gap between consecutive sorted blocks) with unsigned range rejection and half-range binary search.
2. Compact 256-byte stack-allocated 16-byte granule bitset filter (with automatic saturation fallback for blocks spanning >= 2048 granules, guaranteeing zero false definite leaks).
3. Widened `work` list from `uint16_t*` to `uint32_t*` (lifting the 65,535-block cap) and added chunked `ScanOptions::on_chunk` callback cadence.

| Live blocks | Words scanned | Baseline (`us/scan`) | Optimized (`us/scan`) | Baseline (`ns/word`) | Optimized (`ns/word`) | Speedup | R/P/I/D parity |
|---:|---:|---:|---:|---:|---:|---:|:---|
| 100 | 3,952 | 22.93 | 4.91 | 5.80 | 1.24 | **4.67x** | 14/10/21/55 (exact) |
| 1,000 | 20,824 | 241.23 | 38.33 | 11.58 | 1.84 | **6.29x** | 119/100/227/554 (exact) |
| 5,000 | 95,500 | 1,435.43 | 263.00 | 15.03 | 2.75 | **5.46x** | 588/500/1133/2779 (exact) |
| 50,000 | 935,792 | 15,813.80 | 2,512.59 | 16.90 | 2.68 | **6.29x** | 3221/0/11363/35416 (exact) |

All tested sizes exceed the >=2x speedup target (4.67x–6.29x) with exact classification parity across reachable (`R`), possible (`P`), indirect (`I`), and definite (`D`) blocks.

---

## Hardware Verification Checklist

### 1. ESP32 (Internal DRAM, `firmware/esp32_leaks`)
- [ ] Build & flash `[env:esp32dev]` with **Check memory errors** enabled; verify `leak_definite` (64 B), `leak_indirect` (16 B + 48 B), and `leak_interior` (200 B) appear with `internal` region badges and `took X.X ms` scan duration.
- [ ] Build & flash `[env:esp32dev_bench_100]` and `[env:esp32dev_bench_1k]`; verify no TWDT resets (`vTaskDelay(1)` every 8192 words) and steady scan latency in the Memcheck banner.
- [ ] Confirm `keep_global`, `stack_holder_task`, and `churn_task` produce zero false leaks.

### 2. ESP32-S3 with PSRAM (`[env:esp32s3_psram_bench_5k]`)
- [ ] Build & flash `[env:esp32s3_psram_bench_5k]` (`sdkconfig.defaults.psram`) with **Check memory errors** enabled.
- [ ] Confirm both `internal` and `external` region ranges are reported via `kKindScanMeta`, and `bench_leak_external()` shows with the `external` badge.
- [ ] Confirm `g_ext_bss_root` (`EXT_RAM_BSS_ATTR`) keeps its internal target block reachable (zero false leaks).
- [ ] Confirm no 50–200 ms 1 Hz stalls from comprehensive heap poisoning (PSRAM integrity check runs every 15 s; internal runs every 1 s).
- [ ] Confirm scan scratch allocates in PSRAM first (falling back to internal DRAM only if unavailable) and `lost_untruncated` displays when >1024 blocks are lost.

### 3. STM32 (Cortex-M, `agent/stm32/`)
- [ ] Build a PlatformIO `ststm32` project with **Check memory errors** enabled (`MALGRIND_MEMCHECK=1`); verify `-Wl,--wrap=_malloc_r/_calloc_r/_realloc_r/_free_r` links cleanly.
- [ ] Confirm `HELLO` advertises `kCapAllocs | kCapErrors` and alloc/free/error frames arrive on the host.
- [ ] Trigger **Scan now** (`kCmdScan`) and wait for periodic 5 s scan; verify leak scans run strictly in thread context (`!in_isr()`), never inside `SysTick_Handler`, and emit both `kKindLeaks` and `kKindScanMeta`.

### 4. RP2040 (Cortex-M0+, `agent/rp2040/`)
- [ ] Build a PlatformIO `raspberrypi` (`arduino` or `picosdk`) project with **Check memory errors** enabled (`MALGRIND_MEMCHECK=1`); verify zero symbol collision with `pico_malloc`'s `--wrap=malloc`.
- [ ] Verify dual-core safety (SIO hardware spinlock + `PRIMASK`) under allocations from core 0 and core 1.
- [ ] Verify leak scans run in thread context only (`!in_isr()`), reporting `internal` region and microsecond scan duration from `TIMERAWL`.
