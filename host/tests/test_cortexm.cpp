// Host unit tests for the shared Cortex-M port (`platforms/cortexm/`).
#include "malgrind/platform/cortexm.hpp"

#include "malgrind/profiler.hpp"
#include "wire.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <queue>
#include <utility>
#include <variant>
#include <vector>

namespace {

struct MockHarness {
    std::vector<std::uint8_t> tx;
    std::queue<std::uint8_t> rx;
    std::vector<std::uint32_t> cycle_seq;
    std::size_t cycle_idx = 0;
    std::uint32_t fallback_cycles = 0;
    std::uint32_t now_ms = 0;
    std::vector<std::pair<bool, std::uint16_t>> state_changes;

    void clear_io() {
        tx.clear();
        while (!rx.empty()) rx.pop();
        state_changes.clear();
    }

    void push_rx(const std::vector<std::uint8_t>& bytes) {
        for (std::uint8_t b : bytes) rx.push(b);
    }

    std::uint32_t next_cycle() {
        if (cycle_idx < cycle_seq.size()) {
            return cycle_seq[cycle_idx++];
        }
        return fallback_cycles;
    }
};

void mock_write(void* ctx, const std::uint8_t* data, std::size_t len) {
    auto* h = static_cast<MockHarness*>(ctx);
    h->tx.insert(h->tx.end(), data, data + len);
}

std::size_t mock_read(void* ctx, std::uint8_t* dst, std::size_t cap) {
    auto* h = static_cast<MockHarness*>(ctx);
    std::size_t n = 0;
    while (n < cap && !h->rx.empty()) {
        dst[n++] = h->rx.front();
        h->rx.pop();
    }
    return n;
}

std::uint32_t mock_cycles(void* ctx) {
    return static_cast<MockHarness*>(ctx)->next_cycle();
}

std::uint32_t mock_millis(void* ctx) {
    return static_cast<MockHarness*>(ctx)->now_ms;
}

void mock_on_state_change(void* ctx, bool sampling, std::uint16_t rate_hz) {
    static_cast<MockHarness*>(ctx)->state_changes.emplace_back(sampling, rate_hz);
}

ExceptionFrame make_frame(std::uint32_t pc, std::uint32_t lr) {
    return ExceptionFrame{
        .r0 = 0,
        .r1 = 0,
        .r2 = 0,
        .r3 = 0,
        .r12 = 0,
        .lr = lr,
        .pc = pc,
        .xpsr = 0x01000000u,
    };
}

malgrind::host::FrameReader::Result drain_tx(MockHarness& h) {
    malgrind::host::FrameReader reader;
    auto res = reader.feed(h.tx);
    h.tx.clear();
    return res;
}

void test_uninitialized_and_config_validation() {
    MockHarness h;
    const ExceptionFrame f = make_frame(0x08001001u, 0x08002001u);

    // Must be safe no-ops before init.
    malgrind_cortexm_sample_isr(0, &f);
    malgrind_cortexm_poll();
    assert(h.tx.empty());

    // Invalid configs must return false.
    CortexMConfig bad_no_write{
        .target_name = "stm32",
        .cpu_hz = 168'000'000,
        .rate_hz = 997,
        .start_sampling = true,
        .num_cores = 1,
        .has_dwt_cyccnt = true,
        .ctx = &h,
        .write_bytes = nullptr,
        .read_bytes = mock_read,
        .cycle_counter = mock_cycles,
        .millis = mock_millis,
        .on_state_change = mock_on_state_change,
    };
    assert(!malgrind_cortexm_init(bad_no_write));

    CortexMConfig bad_no_millis = bad_no_write;
    bad_no_millis.write_bytes = mock_write;
    bad_no_millis.millis = nullptr;
    assert(!malgrind_cortexm_init(bad_no_millis));

    CortexMConfig bad_zero_cores = bad_no_write;
    bad_zero_cores.write_bytes = mock_write;
    bad_zero_cores.num_cores = 0;
    assert(!malgrind_cortexm_init(bad_zero_cores));

    CortexMConfig bad_too_many_cores = bad_no_write;
    bad_too_many_cores.write_bytes = mock_write;
    bad_too_many_cores.num_cores = static_cast<std::uint8_t>(malgrind::kMaxCores + 1u);
    assert(!malgrind_cortexm_init(bad_too_many_cores));
}

void test_depth2_and_exc_return_filtering() {
    MockHarness h;
    const CortexMConfig cfg{
        .target_name = "stm32f4",
        .cpu_hz = 168'000'000,
        .rate_hz = 997,
        .start_sampling = true,
        .num_cores = 1,
        .has_dwt_cyccnt = true,
        .ctx = &h,
        .write_bytes = mock_write,
        .read_bytes = mock_read,
        .cycle_counter = mock_cycles,
        .millis = mock_millis,
        .on_state_change = nullptr,
    };
    assert(malgrind_cortexm_init(cfg));

    // Null frame and invalid core_id are ignored.
    malgrind_cortexm_sample_isr(0, nullptr);
    const ExceptionFrame normal = make_frame(0x08001235u, 0x08001011u);
    malgrind_cortexm_sample_isr(1, &normal);

    // Valid leaf + LR with Thumb bits set -> masked with ~1u.
    malgrind_cortexm_sample_isr(0, &normal);

    // Zero LR and ARM EXC_RETURN values -> depth 1 only.
    const std::uint32_t filtered_lrs[] = {
        0u,
        0xFFFFFFF1u,
        0xFFFFFFF9u,
        0xFFFFFFFDu,
        0xFFFFFFE1u,
        0xFFFFFFE9u,
        0xFFFFFFEDu,
    };
    for (std::uint32_t lr : filtered_lrs) {
        const ExceptionFrame f = make_frame(0x08002003u, lr);
        malgrind_cortexm_sample_isr(0, &f);
    }

    h.now_ms = 250;
    malgrind_cortexm_poll();

    const auto res = drain_tx(h);
    assert(res.text.empty());
    assert(res.messages.size() == 1);
    {
        const auto& hello = std::get<malgrind::host::Hello>(res.messages[0]);
        assert(hello.arch == malgrind::Arch::ArmV7M && hello.state == 1 && hello.rate_hz == 997);
    }
    assert(res.frames.size() == 1);

    const auto& frame = res.frames[0];
    assert(frame.arch == malgrind::Arch::ArmV7M);
    assert(frame.ncores == 1 && frame.core == 0);
    assert(frame.cpu_hz == 168'000'000);
    assert(frame.rate_hz == 997);
    assert(frame.samples == 8 && frame.dropped == 0);
    assert(frame.stacks.size() == 2);

    bool saw_depth2 = false;
    bool saw_depth1 = false;
    for (const auto& st : frame.stacks) {
        if (st.pcs.size() == 2) {
            saw_depth2 = true;
            assert(st.count == 1);
            assert(st.pcs == (std::vector<std::uint32_t>{0x08001234u, 0x08001010u}));
        } else if (st.pcs.size() == 1) {
            saw_depth1 = true;
            assert(st.count == 7);
            assert(st.pcs == (std::vector<std::uint32_t>{0x08002002u}));
        } else {
            assert(false);
        }
    }
    assert(saw_depth2 && saw_depth1);
}

void test_cycle_accounting_dwt_and_1us_timer() {
    // 1. DWT CYCCNT wraparound + flush overhead accounting excluding write_bytes wait time.
    {
        MockHarness h;
        h.cycle_seq = {
            // First ISR sample: 0xFFFFFFF0 -> 0x00000010 => 32 cycles.
            0xFFFFFFF0u, 0x00000010u,
            // First flush: start=0x100, tw=0x110, tw_end=0x160 (wait=80), end=0x1A0 (total=160 -> cpu=80).
            0x00000100u, 0x00000110u, 0x00000160u, 0x000001A0u,
            // Second ISR sample: 0x200 -> 0x240 => 64 cycles.
            0x00000200u, 0x00000240u,
        };
        h.fallback_cycles = 0x00000300u;

        const CortexMConfig cfg{
            .target_name = "stm32f4",
            .cpu_hz = 168'000'000,
            .rate_hz = 997,
            .start_sampling = true,
            .num_cores = 1,
            .has_dwt_cyccnt = true,
            .ctx = &h,
            .write_bytes = mock_write,
            .read_bytes = nullptr,
            .cycle_counter = mock_cycles,
            .millis = mock_millis,
            .on_state_change = nullptr,
        };
        assert(malgrind_cortexm_init(cfg));

        const ExceptionFrame f = make_frame(0x08003001u, 0x08003101u);
        malgrind_cortexm_sample_isr(0, &f);
        h.now_ms = 250;
        malgrind_cortexm_poll();

        auto res1 = drain_tx(h);
        assert(res1.frames.size() == 1);
        assert(res1.frames[0].isr_avg == 32u);
        assert(res1.frames[0].isr_max == 32u);
        assert(res1.frames[0].flush_cyc == 0u);

        malgrind_cortexm_sample_isr(0, &f);
        h.now_ms = 500;
        malgrind_cortexm_poll();

        auto res2 = drain_tx(h);
        assert(res2.frames.size() == 1);
        assert(res2.frames[0].isr_avg == 64u);
        assert(res2.frames[0].isr_max == 64u);
        assert(res2.frames[0].flush_cyc == 80u);
    }

    // 2. Cortex-M0/M0+ (!has_dwt_cyccnt): 1 us hardware timer scaling + 32-bit wraparound.
    {
        MockHarness h;
        h.cycle_seq = {
            // Sample 1: 1000 us -> 1020 us => 20 us * 125_000_000 / 1_000_000 = 2500 cycles.
            1000u, 1020u,
            // Sample 2 (wraps 32-bit counter): 0xFFFFFFF6 -> 0x0000000A => 20 us = 2500 cycles.
            0xFFFFFFF6u, 0x0000000Au,
        };
        h.fallback_cycles = 5000u;

        const CortexMConfig cfg{
            .target_name = "rp2040",
            .cpu_hz = 125'000'000,
            .rate_hz = 997,
            .start_sampling = true,
            .num_cores = 1,
            .has_dwt_cyccnt = false,
            .ctx = &h,
            .write_bytes = mock_write,
            .read_bytes = nullptr,
            .cycle_counter = mock_cycles,
            .millis = mock_millis,
            .on_state_change = nullptr,
        };
        assert(malgrind_cortexm_init(cfg));

        const ExceptionFrame f = make_frame(0x20000101u, 0x10000501u);
        malgrind_cortexm_sample_isr(0, &f);
        malgrind_cortexm_sample_isr(0, &f);

        h.now_ms = 250;
        malgrind_cortexm_poll();

        const auto res = drain_tx(h);
        assert(res.frames.size() == 1);
        assert(res.frames[0].samples == 2);
        assert(res.frames[0].isr_avg == 2500u);
        assert(res.frames[0].isr_max == 2500u);
    }
}

void test_sleeping_boot_commands_and_stop() {
    MockHarness h;
    const CortexMConfig cfg{
        .target_name = "stm32g4",
        .cpu_hz = 170'000'000,
        .rate_hz = 997,
        .start_sampling = false,
        .num_cores = 1,
        .has_dwt_cyccnt = true,
        .ctx = &h,
        .write_bytes = mock_write,
        .read_bytes = mock_read,
        .cycle_counter = mock_cycles,
        .millis = mock_millis,
        .on_state_change = mock_on_state_change,
    };
    assert(malgrind_cortexm_init(cfg));

    // Sleeping: ISR samples must be ignored.
    const ExceptionFrame f = make_frame(0x08004001u, 0x08004021u);
    malgrind_cortexm_sample_isr(0, &f);

    // First poll at t=0 emits sleeping HELLO beacon.
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.frames.empty());
        assert(res.messages.size() == 1);
        const auto& hello = std::get<malgrind::host::Hello>(res.messages[0]);
        assert(hello.seq == 0);
        assert(hello.arch == malgrind::Arch::ArmV7M);
        assert(hello.ncores == 1);
        assert(hello.cpu_hz == 170'000'000);
        assert(hello.agent_ver == 2);
        assert(hello.caps == malgrind::kCapSamples);
        assert(hello.state == 0);
        assert(hello.rate_hz == 997);
        assert(hello.analyses == 0);
    }

    // 500 ms later: no periodic HELLO yet.
    h.now_ms = 500;
    malgrind_cortexm_poll();
    assert(h.tx.empty());

    // 1000 ms later: second sleeping HELLO beacon.
    h.now_ms = 1000;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.frames.empty());
        assert(res.messages.size() == 1);
        const auto& hello = std::get<malgrind::host::Hello>(res.messages[0]);
        assert(hello.seq == 1 && hello.state == 0);
    }

    // Send wire v2 START with updated rate_hz = 500.
    h.now_ms = 1050;
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdStart, 500, malgrind::kCapSamples}));
    malgrind_cortexm_poll();
    assert(h.state_changes.size() == 1);
    assert(h.state_changes[0] == (std::pair<bool, std::uint16_t>{true, 500}));
    {
        const auto res = drain_tx(h);
        assert(res.frames.empty());
        assert(res.messages.size() == 1);
        const auto& hello = std::get<malgrind::host::Hello>(res.messages[0]);
        assert(hello.state == 1 && hello.rate_hz == 500 && hello.analyses == malgrind::kCapSamples);
    }

    // Record depth-2 sample; verify it does not flush before 250 ms, then flushes at 250 ms.
    malgrind_cortexm_sample_isr(0, &f);
    h.now_ms = 1299;
    malgrind_cortexm_poll();
    assert(h.tx.empty());

    h.now_ms = 1300;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.messages.empty());
        assert(res.frames.size() == 1);
        assert(res.frames[0].arch == malgrind::Arch::ArmV7M);
        assert(res.frames[0].rate_hz == 500);
        assert(res.frames[0].samples == 1);
        assert(res.frames[0].stacks.size() == 1);
        assert(res.frames[0].stacks[0].pcs == (std::vector<std::uint32_t>{0x08004000u, 0x08004020u}));
    }

    // Test START rate clamping [10..5000] and default on rate_hz == 0.
    h.state_changes.clear();
    h.now_ms = 1310;
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdStart, 2, malgrind::kCapSamples}));
    malgrind_cortexm_poll();
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdStart, 10000, malgrind::kCapSamples}));
    malgrind_cortexm_poll();
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdStart, 0, malgrind::kCapSamples}));
    malgrind_cortexm_poll();
    assert(h.state_changes.size() == 3);
    assert(h.state_changes[0] == (std::pair<bool, std::uint16_t>{true, 10}));
    assert(h.state_changes[1] == (std::pair<bool, std::uint16_t>{true, 5000}));
    assert(h.state_changes[2] == (std::pair<bool, std::uint16_t>{true, 997}));
    h.tx.clear();

    // Send HELLO command while active.
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdHello, 0, 0}));
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.messages.size() == 1);
        assert(std::get<malgrind::host::Hello>(res.messages[0]).state == 1);
    }

    // Send STOP command -> stops recording, notifies callback, and resumes sleeping HELLO beacons.
    h.state_changes.clear();
    h.now_ms = 1400;
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdStop, 0, 0}));
    malgrind_cortexm_poll();
    assert(h.state_changes.size() == 1);
    assert(h.state_changes[0] == (std::pair<bool, std::uint16_t>{false, 997}));
    {
        const auto res = drain_tx(h);
        assert(res.frames.empty());
        assert(res.messages.size() == 1);
        const auto& hello = std::get<malgrind::host::Hello>(res.messages[0]);
        assert(hello.state == 0 && hello.analyses == 0);
    }

    // Samples while stopped must not be recorded; after 1000 ms, periodic sleeping HELLO resumes.
    malgrind_cortexm_sample_isr(0, &f);
    h.now_ms = 2400;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.frames.empty());
        assert(res.messages.size() == 1);
        assert(std::get<malgrind::host::Hello>(res.messages[0]).state == 0);
    }
}

void test_active_boot_dual_core_and_millis_wraparound() {
    MockHarness h;
    h.now_ms = 0xFFFFFF80u;
    const CortexMConfig cfg{
        .target_name = "rp2040",
        .cpu_hz = 133'000'000,
        .rate_hz = 400,
        .start_sampling = true,
        .num_cores = 2,
        .has_dwt_cyccnt = false,
        .ctx = &h,
        .write_bytes = mock_write,
        .read_bytes = nullptr,
        .cycle_counter = mock_cycles,
        .millis = mock_millis,
        .on_state_change = nullptr,
    };
    assert(malgrind_cortexm_init(cfg));

    const ExceptionFrame f0 = make_frame(0x10001001u, 0x10002001u);
    const ExceptionFrame f1 = make_frame(0x10003001u, 0xFFFFFFFDu);
    malgrind_cortexm_sample_isr(0, &f0);
    malgrind_cortexm_sample_isr(1, &f1);

    // Advance 250 ms across 32-bit millis wraparound.
    h.now_ms = static_cast<std::uint32_t>(0xFFFFFF80u + 250u);
    malgrind_cortexm_poll();

    const auto res = drain_tx(h);
    assert(res.messages.size() == 1);
    assert(std::get<malgrind::host::Hello>(res.messages[0]).state == 1);
    assert(res.frames.size() == 2);
    assert(res.frames[0].arch == malgrind::Arch::ArmV7M);
    assert(res.frames[0].ncores == 2 && res.frames[0].core == 0);
    assert(res.frames[0].rate_hz == 400 && res.frames[0].samples == 1);
    assert(res.frames[0].stacks.size() == 1);
    assert(res.frames[0].stacks[0].pcs == (std::vector<std::uint32_t>{0x10001000u, 0x10002000u}));

    assert(res.frames[1].arch == malgrind::Arch::ArmV7M);
    assert(res.frames[1].ncores == 2 && res.frames[1].core == 1);
    assert(res.frames[1].rate_hz == 400 && res.frames[1].samples == 1);
    assert(res.frames[1].stacks.size() == 1);
    assert(res.frames[1].stacks[0].pcs == (std::vector<std::uint32_t>{0x10003000u}));
}

void test_armv6m_and_set_cpu_hz_preserves_state() {
    assert(malgrind::host::arch_name(malgrind::Arch::ArmV6M) == "armv6m");
    MockHarness h;
    const CortexMConfig cfg{
        .target_name = "rp2040",
        .cpu_hz = 16'000'000,
        .rate_hz = 500,
        .start_sampling = true,
        .num_cores = 1,
        .has_dwt_cyccnt = false,
        .ctx = &h,
        .write_bytes = mock_write,
        .read_bytes = mock_read,
        .cycle_counter = mock_cycles,
        .millis = mock_millis,
        .on_state_change = mock_on_state_change,
        .arch = malgrind::Arch::ArmV6M,
        .tick_hz = 1000,
    };
    assert(malgrind_cortexm_init(cfg));

    const ExceptionFrame f = make_frame(0x10001001u, 0x10002001u);
    malgrind_cortexm_sample_isr(0, &f);

    // Boot PLL lock updates cpu_hz without clobbering sampling state, rate, or buffered samples.
    malgrind_cortexm_set_cpu_hz(125'000'000);

    h.now_ms = 250;
    malgrind_cortexm_poll();

    const auto res = drain_tx(h);
    assert(res.messages.size() == 1);
    const auto& hello = std::get<malgrind::host::Hello>(res.messages[0]);
    assert(hello.arch == malgrind::Arch::ArmV6M);
    assert(hello.cpu_hz == 125'000'000);
    assert(hello.state == 1 && hello.rate_hz == 500);

    assert(res.frames.size() == 1);
    assert(res.frames[0].arch == malgrind::Arch::ArmV6M);
    assert(res.frames[0].cpu_hz == 125'000'000);
    assert(res.frames[0].rate_hz == 500);
    assert(res.frames[0].samples == 1);
}

void test_bresenham_decimation() {
    MockHarness h;
    const CortexMConfig cfg{
        .target_name = "rp2040",
        .cpu_hz = 125'000'000,
        .rate_hz = 250,
        .start_sampling = true,
        .num_cores = 2,
        .has_dwt_cyccnt = false,
        .ctx = &h,
        .write_bytes = mock_write,
        .read_bytes = mock_read,
        .cycle_counter = mock_cycles,
        .millis = mock_millis,
        .on_state_change = nullptr,
        .arch = malgrind::Arch::ArmV6M,
        .tick_hz = 1000,
    };
    assert(malgrind_cortexm_init(cfg));

    const ExceptionFrame f0 = make_frame(0x10001001u, 0x10002001u);
    const ExceptionFrame f1 = make_frame(0x10003001u, 0x10004001u);
    for (int i = 0; i < 1000; ++i) {
        malgrind_cortexm_sample_isr(0, &f0);
        malgrind_cortexm_sample_isr(1, &f1);
    }

    h.now_ms = 250;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.frames.size() == 2);
        assert(res.frames[0].core == 0 && res.frames[0].samples == 250);
        assert(res.frames[1].core == 1 && res.frames[1].samples == 250);
    }

    // Reconfigure rate_hz = 333 via START command -> exactly 333 samples per 1000 ticks.
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdStart, 333, malgrind::kCapSamples}));
    malgrind_cortexm_poll();
    h.tx.clear();

    for (int i = 0; i < 1000; ++i) {
        malgrind_cortexm_sample_isr(0, &f0);
    }
    h.now_ms = 500;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.frames.size() == 2);
        assert(res.frames[0].core == 0 && res.frames[0].samples == 333);
        assert(res.frames[1].core == 1 && res.frames[1].samples == 0);
    }

    // rate_hz >= tick_hz records every tick without dropping.
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdStart, 1000, malgrind::kCapSamples}));
    malgrind_cortexm_poll();
    h.tx.clear();

    for (int i = 0; i < 100; ++i) {
        malgrind_cortexm_sample_isr(0, &f0);
    }
    h.now_ms = 750;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.frames.size() == 2);
        assert(res.frames[0].samples == 100);
    }
}

struct ExtendedHarness : MockHarness {
    int settle_calls = 0;
    int scan_calls = 0;
    std::uint32_t heap_free = 12'345;
};

std::size_t mock_heap_stats(void* ctx, malgrind::HeapRegion* out, std::size_t max_n) {
    if (max_n == 0u) return 0u;
    auto* h = static_cast<ExtendedHarness*>(ctx);
    out[0] = malgrind::HeapRegion{
        .region = malgrind::kHeapInternal,
        .total = 65'536,
        .free = h->heap_free,
        .min_free = 10'000,
        .largest = h->heap_free,
    };
    return 1u;
}

void mock_settle(void* ctx) {
    ++static_cast<ExtendedHarness*>(ctx)->settle_calls;
}

void mock_on_scan(void* ctx) {
    ++static_cast<ExtendedHarness*>(ctx)->scan_calls;
}

void test_heap_stats_analyses_mask_settle_and_scan() {
    ExtendedHarness h;
    const CortexMConfig cfg{
        .target_name = "stm32f4",
        .cpu_hz = 100'000'000,
        .rate_hz = 1000,
        .start_sampling = false,
        .num_cores = 1,
        .has_dwt_cyccnt = true,
        .ctx = &h,
        .write_bytes = mock_write,
        .read_bytes = mock_read,
        .cycle_counter = mock_cycles,
        .millis = mock_millis,
        .on_state_change = mock_on_state_change,
        .arch = malgrind::Arch::ArmV7M,
        .tick_hz = 1000,
        .heap_stats = mock_heap_stats,
        .settle = mock_settle,
        .on_scan = mock_on_scan,
    };
    assert(malgrind_cortexm_init(cfg));

    // Initial sleeping HELLO advertises samples + heap caps.
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.messages.size() == 1);
        const auto& hello = std::get<malgrind::host::Hello>(res.messages[0]);
        assert(hello.caps == (malgrind::kCapSamples | malgrind::kCapHeap));
        assert(hello.state == 0 && hello.analyses == 0);
    }

    // START with extra unsupported analyses bits -> masked down to supported caps.
    h.push_rx(malgrind::host::encode_command(malgrind::Command{
        malgrind::kCmdStart, 1000,
        malgrind::kCapSamples | malgrind::kCapHeap | malgrind::kCapTasks | malgrind::kCapAllocs}));
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.messages.size() == 1);
        const auto& hello = std::get<malgrind::host::Hello>(res.messages[0]);
        assert(hello.state == 1);
        assert(hello.analyses == (malgrind::kCapSamples | malgrind::kCapHeap));
    }

    const ExceptionFrame f = make_frame(0x08001001u, 0x08002001u);
    malgrind_cortexm_sample_isr(0, &f);
    h.now_ms = 250;
    malgrind_cortexm_poll();
    assert(h.settle_calls == 1);
    {
        const auto res = drain_tx(h);
        assert(res.frames.size() == 1 && res.frames[0].samples == 1);
        assert(res.messages.empty());
    }

    // At 1000 ms, periodic HeapStats frame is emitted.
    h.now_ms = 1000;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.messages.size() == 1);
        const auto& heap = std::get<malgrind::host::HeapStats>(res.messages[0]);
        assert(heap.t_ms == 1000 && heap.regions.size() == 1);
        assert(heap.regions[0].total == 65'536 && heap.regions[0].free == 12'345);
    }

    // START with heap-only analysis disables sample recording & flushing while keeping heap telemetry.
    h.settle_calls = 0;
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdStart, 1000, malgrind::kCapHeap}));
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.messages.size() == 1);
        assert(std::get<malgrind::host::Hello>(res.messages[0]).analyses == malgrind::kCapHeap);
    }

    malgrind_cortexm_sample_isr(0, &f);
    h.now_ms = 1250;
    malgrind_cortexm_poll();
    assert(h.settle_calls == 0);
    assert(h.tx.empty());

    h.now_ms = 2000;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(h);
        assert(res.frames.empty());
        assert(res.messages.size() == 1);
        const auto& heap = std::get<malgrind::host::HeapStats>(res.messages[0]);
        assert(heap.t_ms == 1000); // relative to g_sampling_start_ms (1000), not absolute millis (2000)
    }

    // kCmdScan invokes on_scan callback.
    assert(h.scan_calls == 0);
    h.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdScan, 0, 0}));
    malgrind_cortexm_poll();
    assert(h.scan_calls == 1);

    // Verify in_isr flag is set while malgrind_cortexm_sample_isr executes and cleared afterward.
    {
        struct InIsrProbe {
            MockHarness base;
            bool saw_core0_active = false;
            bool saw_core1_active = false;
        } probe;
        CortexMConfig probe_cfg = cfg;
        probe_cfg.num_cores = 2;
        probe_cfg.ctx = &probe;
        probe_cfg.write_bytes = [](void* ctx, const std::uint8_t* data, std::size_t len) {
            mock_write(&static_cast<InIsrProbe*>(ctx)->base, data, len);
        };
        probe_cfg.read_bytes = [](void* ctx, std::uint8_t* dst, std::size_t cap) {
            return mock_read(&static_cast<InIsrProbe*>(ctx)->base, dst, cap);
        };
        probe_cfg.cycle_counter = [](void* ctx) {
            auto* p = static_cast<InIsrProbe*>(ctx);
            p->saw_core0_active = p->saw_core0_active || malgrind_cortexm_in_isr(0);
            p->saw_core1_active = p->saw_core1_active || malgrind_cortexm_in_isr(1);
            return p->base.next_cycle();
        };
        probe_cfg.millis = [](void* ctx) { return static_cast<InIsrProbe*>(ctx)->base.now_ms; };
        probe_cfg.on_state_change = nullptr;
        probe_cfg.heap_stats = nullptr;
        probe_cfg.settle = nullptr;
        probe_cfg.on_scan = nullptr;
        probe_cfg.start_sampling = true;
        assert(malgrind_cortexm_init(probe_cfg));
        assert(!malgrind_cortexm_in_isr(0) && !malgrind_cortexm_in_isr(1));
        malgrind_cortexm_sample_isr(0, &f);
        assert(probe.saw_core0_active && !probe.saw_core1_active);
        assert(!malgrind_cortexm_in_isr(0) && !malgrind_cortexm_in_isr(1));
    }
}

#ifdef MALGRIND_MEMCHECK
void test_cortexm_memcheck_events_and_isr_gated_scan() {
    struct McHarness {
        MockHarness base;
        bool in_isr = false;
        std::uint32_t now_us = 1000;
        std::vector<std::uintptr_t> root_words;
    };
    McHarness mh;
    mh.base.now_ms = 1000;

    // Backing buffers for two synthetic blocks: block 0 is rooted, block 1 is leaked.
    std::vector<std::uintptr_t> blk0(8, 0);
    std::vector<std::uintptr_t> blk1(8, 0);
    mh.root_words.push_back(reinterpret_cast<std::uintptr_t>(blk0.data()));

    CortexMConfig cfg{};
    cfg.target_name = "stm32";
    cfg.cpu_hz = 168'000'000;
    cfg.rate_hz = 997;
    cfg.start_sampling = true;
    cfg.num_cores = 1;
    cfg.has_dwt_cyccnt = true;
    cfg.ctx = &mh;
    cfg.write_bytes = [](void* ctx, const std::uint8_t* data, std::size_t len) {
        mock_write(&static_cast<McHarness*>(ctx)->base, data, len);
    };
    cfg.read_bytes = [](void* ctx, std::uint8_t* dst, std::size_t cap) {
        return mock_read(&static_cast<McHarness*>(ctx)->base, dst, cap);
    };
    cfg.millis = [](void* ctx) { return static_cast<McHarness*>(ctx)->base.now_ms; };
    cfg.in_isr = [](void* ctx) { return static_cast<McHarness*>(ctx)->in_isr; };
    cfg.time_us = [](void* ctx) {
        auto* h = static_cast<McHarness*>(ctx);
        const std::uint32_t v = h->now_us;
        h->now_us += 250;
        return v;
    };
    cfg.collect_roots = [](void* ctx, malgrind::ScanRange* out, std::size_t max_n) -> std::size_t {
        auto* h = static_cast<McHarness*>(ctx);
        if (max_n == 0 || h->root_words.empty()) return 0;
        out[0] = {reinterpret_cast<std::uintptr_t>(h->root_words.data()),
                  reinterpret_cast<std::uintptr_t>(h->root_words.data() + h->root_words.size())};
        return 1;
    };

    assert(malgrind_cortexm_init(cfg));

    // First poll emits HELLO advertising kCapAllocs | kCapErrors.
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(mh.base);
        assert(res.messages.size() == 1);
        const auto& hello = std::get<malgrind::host::Hello>(res.messages[0]);
        assert((hello.caps & malgrind::kCapAllocs) != 0);
        assert((hello.caps & malgrind::kCapErrors) != 0);
    }

    // Record two allocs and one error; flush at +250 ms.
    malgrind_cortexm_record_alloc(reinterpret_cast<std::uintptr_t>(blk0.data()), blk0.size() * sizeof(std::uintptr_t),
                                  0x08001001u);
    malgrind_cortexm_record_alloc(reinterpret_cast<std::uintptr_t>(blk1.data()), blk1.size() * sizeof(std::uintptr_t),
                                  0x08002001u);
    malgrind_cortexm_record_error(malgrind::kErrAllocFailed, 4096u, 0x08003001u);

    mh.base.now_ms = 1250;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(mh.base);
        bool saw_allocs = false, saw_err = false;
        for (const auto& msg : res.messages) {
            if (const auto* ab = std::get_if<malgrind::host::AllocBatch>(&msg)) {
                saw_allocs = (ab->records.size() == 2);
            } else if (const auto* err = std::get_if<malgrind::host::AgentError>(&msg)) {
                saw_err = (err->code == malgrind::kErrAllocFailed && err->arg == 4096u);
            }
        }
        assert(saw_allocs && saw_err);
    }

    // Request kCmdScan while in_isr == true: scan MUST NOT run inside ISR!
    mh.in_isr = true;
    mh.base.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdScan, 0, 0}));
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(mh.base);
        for (const auto& msg : res.messages) {
            assert(!std::holds_alternative<malgrind::host::LeakScanPart>(msg));
            assert(!std::holds_alternative<malgrind::host::ScanMeta>(msg));
        }
    }

    // Leave ISR: next poll runs the pending scan and emits LeakScanPart + ScanMeta!
    mh.in_isr = false;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(mh.base);
        bool saw_leaks = false, saw_meta = false;
        for (const auto& msg : res.messages) {
            if (const auto* lp = std::get_if<malgrind::host::LeakScanPart>(&msg)) {
                saw_leaks = true;
                assert(lp->seq == 0 && lp->last && lp->blocks == 2 && lp->lost_total == 1 && lp->entries.size() == 1);
                assert(lp->entries[0].cls == malgrind::kLeakDefinite);
            } else if (const auto* sm = std::get_if<malgrind::host::ScanMeta>(&msg)) {
                saw_meta = true;
                assert(sm->scan_us == 250 && sm->lost_untruncated == 1 && sm->ranges.size() == 1);
                assert(sm->ranges[0].region == malgrind::kScanRegionInternal);
            }
        }
        assert(saw_leaks && saw_meta);
    }

    // Non-blocking 100 ms follow-up scan scheduled by kCmdScan (1250 + 100 = 1350).
    mh.base.now_ms = 1300;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(mh.base);
        for (const auto& msg : res.messages) {
            assert(!std::holds_alternative<malgrind::host::LeakScanPart>(msg));
        }
    }

    // Still gated while in ISR at t = 1350.
    mh.base.now_ms = 1350;
    mh.in_isr = true;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(mh.base);
        for (const auto& msg : res.messages) {
            assert(!std::holds_alternative<malgrind::host::LeakScanPart>(msg));
        }
    }

    // Leaving ISR emits the second scan (seq == 1), and no third scan follows at t = 1450.
    mh.in_isr = false;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(mh.base);
        bool saw_second = false;
        for (const auto& msg : res.messages) {
            if (const auto* lp = std::get_if<malgrind::host::LeakScanPart>(&msg)) {
                saw_second = true;
                assert(lp->seq == 1 && lp->last && lp->blocks == 2 && lp->lost_total == 1);
            }
        }
        assert(saw_second);
    }

    mh.base.now_ms = 1450;
    malgrind_cortexm_poll();
    {
        const auto res = drain_tx(mh.base);
        for (const auto& msg : res.messages) {
            assert(!std::holds_alternative<malgrind::host::LeakScanPart>(msg));
        }
    }

    // Verify scratch span helper returns non-empty span.
    std::uintptr_t sb = 0, se = 0;
    malgrind_cortexm_scratch_span(&sb, &se);
    assert(sb != 0 && se > sb);
}

void test_cortexm_memcheck_backward_shift_churn() {
    struct ChurnHarness {
        MockHarness base;
        std::vector<std::uintptr_t> root_words;
    } ch;
    ch.base.now_ms = 0;

    std::vector<std::vector<std::uintptr_t>> rooted(16, std::vector<std::uintptr_t>(4, 0));
    std::vector<std::vector<std::uintptr_t>> leaked(16, std::vector<std::uintptr_t>(4, 0));
    for (auto& b : rooted) ch.root_words.push_back(reinterpret_cast<std::uintptr_t>(b.data()));

    CortexMConfig cfg{};
    cfg.target_name = "stm32";
    cfg.cpu_hz = 168'000'000;
    cfg.rate_hz = 997;
    cfg.start_sampling = true;
    cfg.num_cores = 1;
    cfg.has_dwt_cyccnt = true;
    cfg.ctx = &ch;
    cfg.write_bytes = [](void* ctx, const std::uint8_t* data, std::size_t len) {
        mock_write(&static_cast<ChurnHarness*>(ctx)->base, data, len);
    };
    cfg.read_bytes = [](void* ctx, std::uint8_t* dst, std::size_t cap) {
        return mock_read(&static_cast<ChurnHarness*>(ctx)->base, dst, cap);
    };
    cfg.millis = [](void* ctx) { return static_cast<ChurnHarness*>(ctx)->base.now_ms; };
    cfg.collect_roots = [](void* ctx, malgrind::ScanRange* out, std::size_t max_n) -> std::size_t {
        auto* h = static_cast<ChurnHarness*>(ctx);
        if (max_n == 0 || h->root_words.empty()) return 0;
        out[0] = {reinterpret_cast<std::uintptr_t>(h->root_words.data()),
                  reinterpret_cast<std::uintptr_t>(h->root_words.data() + h->root_words.size())};
        return 1;
    };

    assert(malgrind_cortexm_init(cfg));
    for (auto& b : rooted) {
        malgrind_cortexm_record_alloc(reinterpret_cast<std::uintptr_t>(b.data()), b.size() * sizeof(std::uintptr_t), 0x101u);
    }
    for (auto& b : leaked) {
        malgrind_cortexm_record_alloc(reinterpret_cast<std::uintptr_t>(b.data()), b.size() * sizeof(std::uintptr_t), 0x201u);
    }

    // Churn > kBlockTableCap (512) distinct addresses including forced colliding slots (stride 512 * 8 = 4096).
    for (std::uintptr_t i = 0; i < 640u; ++i) {
        const std::uintptr_t a = 0x20000000u + i * 16u;
        const std::uintptr_t b = 0x20000000u + i * 4096u; // collides in low hash bits
        malgrind_cortexm_record_alloc(a, 16u, 0x301u);
        malgrind_cortexm_record_alloc(b, 16u, 0x301u);
        malgrind_cortexm_record_free(a);
        malgrind_cortexm_record_free(b);
    }

    ch.base.push_rx(malgrind::host::encode_command(malgrind::Command{malgrind::kCmdScan, 0, 0}));
    malgrind_cortexm_poll();
    const auto res = drain_tx(ch.base);
    bool saw_leaks = false;
    for (const auto& msg : res.messages) {
        if (const auto* lp = std::get_if<malgrind::host::LeakScanPart>(&msg)) {
            saw_leaks = true;
            assert(lp->last && lp->blocks == 32 && lp->lost_total == 16 && lp->entries.size() == 16);
        }
    }
    assert(saw_leaks);
}
#endif

// ---- SysTick vector hook (shared by the RP2040 and STM32 agents) ---------------------------------------------

struct FakeVectorMem {
    std::map<std::uint32_t, std::uint32_t> words; // 32-bit target addresses, independent of the host pointer size
    std::map<std::uint32_t, std::uint16_t> halves;
    std::vector<std::uint32_t> writes;
    std::vector<std::uint32_t> vtor_sets;

    static std::uint32_t rd32(void* c, std::uint32_t a) { return static_cast<FakeVectorMem*>(c)->words[a]; }
    static void wr32(void* c, std::uint32_t a, std::uint32_t v) {
        auto* m = static_cast<FakeVectorMem*>(c);
        m->words[a] = v;
        m->writes.push_back(a);
    }
    static std::uint16_t rd16(void* c, std::uint32_t a) { return static_cast<FakeVectorMem*>(c)->halves[a]; }
    static void set_vtor(void* c, std::uint32_t v) { static_cast<FakeVectorMem*>(c)->vtor_sets.push_back(v); }

    // A vector table at `base` whose entry i holds 0x08001001 + 0x100 * i (distinct, Thumb bit set).
    void make_table(std::uint32_t base, std::uint32_t entries) {
        for (std::uint32_t i = 0; i < entries; ++i) words[base + 4u * i] = 0x08001001u + 0x100u * i;
    }

    malgrind::platform::SystickHookEnv env(std::uint32_t vtor, std::uint32_t irq_lines, std::uint32_t copy_addr,
                                           std::uint32_t copy_entries) {
        malgrind::platform::SystickHookEnv e;
        e.ctx = this;
        e.read32 = &rd32;
        e.write32 = &wr32;
        e.read16 = &rd16;
        e.set_vtor = &set_vtor;
        e.vtor = vtor;
        e.irq_lines = irq_lines;
        e.copy_addr = copy_addr;
        e.copy_entries = copy_entries;
        return e;
    }
};

constexpr std::uint32_t kWrapFn = 0x08009001u;
constexpr std::uint32_t kNoopFn = 0x08009101u;
constexpr std::uint32_t kRealFn = 0x08009201u;

void test_systick_hook_copies_flash_table_and_chains() {
    using malgrind::platform::SystickHookStatus;
    FakeVectorMem m;
    m.make_table(0x08000000u, 16 + 64);
    m.halves[0x08001F00u] = 0x4770; // original SysTick handler is real code (`bx lr`)
    m.words[0x08000000u + 15u * 4u] = 0x08001F01u;

    std::uint32_t next = 0;
    auto env = m.env(0x08000000u, 64, 0x20000200u, 128);
    assert(malgrind::platform::systick_hook_install(env, kWrapFn, kNoopFn, kRealFn, &next) == SystickHookStatus::Hooked);

    assert(next == 0x08001F01u);                                  // chain to the handler the table used to hold
    assert(m.vtor_sets.size() == 1 && m.vtor_sets[0] == 0x20000200u);
    assert(m.words[0x20000200u + 15u * 4u] == kWrapFn);           // slot 15 now points at the agent trampoline
    for (std::uint32_t i = 0; i < 16 + 64; ++i) {                 // every other entry copied verbatim
        if (i == 15) continue;
        assert(m.words[0x20000200u + 4u * i] == m.words[0x08000000u + 4u * i]);
    }
    assert(m.words[0x08000000u + 15u * 4u] == 0x08001F01u);       // flash table untouched
}

void test_systick_hook_patches_ram_table_in_place() {
    using malgrind::platform::SystickHookStatus;
    FakeVectorMem m;
    m.make_table(0x20000000u, 16 + 32);
    m.halves[0x08001E00u] = 0x4770;
    m.words[0x20000000u + 15u * 4u] = 0x08001E01u;

    std::uint32_t next = 0;
    auto env = m.env(0x20000000u, 32, 0x20000400u, 128);
    assert(malgrind::platform::systick_hook_install(env, kWrapFn, kNoopFn, kRealFn, &next) == SystickHookStatus::Hooked);
    assert(next == 0x08001E01u);
    assert(m.vtor_sets.empty());                                  // already in RAM: VTOR stays put
    assert(m.words[0x20000000u + 15u * 4u] == kWrapFn);
    assert(m.writes.size() == 1);                                 // only slot 15 written
}

void test_systick_hook_replaces_dead_default_handlers_with_noop() {
    using malgrind::platform::SystickHookStatus;
    for (const std::uint16_t dead : {std::uint16_t{0xBE00}, std::uint16_t{0xE7FE}}) { // `bkpt #0`, `b .`
        FakeVectorMem m;
        m.make_table(0x20000000u, 16 + 32);
        m.words[0x20000000u + 15u * 4u] = 0x100030D3u;
        m.halves[0x100030D2u] = dead;
        std::uint32_t next = 0;
        auto env = m.env(0x20000000u, 32, 0x20000400u, 128);
        assert(malgrind::platform::systick_hook_install(env, kWrapFn, kNoopFn, kRealFn, &next) ==
               SystickHookStatus::Hooked);
        assert(next == kNoopFn);                                  // never chain into a handler that locks the core
    }
}

void test_systick_hook_is_idempotent_and_chains_to_real_when_wrap_already_won() {
    using malgrind::platform::SystickHookStatus;
    FakeVectorMem m;
    m.make_table(0x20000000u, 16 + 32);
    m.words[0x20000000u + 15u * 4u] = kWrapFn;                    // --wrap already redirected the slot
    m.halves[kRealFn & ~1u] = 0x4770;
    std::uint32_t next = 0;
    auto env = m.env(0x20000000u, 32, 0x20000400u, 128);
    assert(malgrind::platform::systick_hook_install(env, kWrapFn, kNoopFn, kRealFn, &next) ==
           SystickHookStatus::AlreadyHooked);
    assert(next == kRealFn);
    assert(m.writes.empty() && m.vtor_sets.empty());

    m.halves[kRealFn & ~1u] = 0xBE00;                             // original is the SDK default: still never chain to it
    assert(malgrind::platform::systick_hook_install(env, kWrapFn, kNoopFn, kRealFn, &next) ==
           SystickHookStatus::AlreadyHooked);
    assert(next == kNoopFn);
}

void test_systick_hook_refuses_unsafe_tables() {
    using malgrind::platform::SystickHookStatus;
    {   // flash table larger than the RAM copy buffer
        FakeVectorMem m;
        m.make_table(0x08000000u, 16 + 240);
        std::uint32_t next = 0;
        auto env = m.env(0x08000000u, 240, 0x20000400u, 128);
        assert(malgrind::platform::systick_hook_install(env, kWrapFn, kNoopFn, kRealFn, &next) ==
               SystickHookStatus::TableTooLarge);
        assert(m.writes.empty() && m.vtor_sets.empty());
    }
    {   // copy buffer not aligned to the table size (80 entries -> 512 B alignment)
        FakeVectorMem m;
        m.make_table(0x08000000u, 16 + 64);
        std::uint32_t next = 0;
        auto env = m.env(0x08000000u, 64, 0x20000100u, 128);
        assert(malgrind::platform::systick_hook_install(env, kWrapFn, kNoopFn, kRealFn, &next) ==
               SystickHookStatus::BadTable);
        assert(m.writes.empty() && m.vtor_sets.empty());
    }
}
} // namespace

int main() {
#ifdef MALGRIND_MEMCHECK
    test_cortexm_memcheck_events_and_isr_gated_scan();
    test_cortexm_memcheck_backward_shift_churn();
    std::puts("cortexm_memcheck ok");
#else
    test_uninitialized_and_config_validation();
    test_depth2_and_exc_return_filtering();
    test_cycle_accounting_dwt_and_1us_timer();
    test_sleeping_boot_commands_and_stop();
    test_active_boot_dual_core_and_millis_wraparound();
    test_armv6m_and_set_cpu_hz_preserves_state();
    test_bresenham_decimation();
    test_heap_stats_analyses_mask_settle_and_scan();
    test_systick_hook_copies_flash_table_and_chains();
    test_systick_hook_patches_ram_table_in_place();
    test_systick_hook_replaces_dead_default_handlers_with_noop();
    test_systick_hook_is_idempotent_and_chains_to_real_when_wrap_already_won();
    test_systick_hook_refuses_unsafe_tables();
    std::puts("cortexm ok");
#endif
}
