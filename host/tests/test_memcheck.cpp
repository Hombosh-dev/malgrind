// LeakTracker and Symbolizer stack_names self-check: alloc/free replay, scan confirmation and join, allocator-frame trimming, errors.
#include "malgrind/leakscan.hpp"
#include "malgrind/profiler.hpp"
#include "memcheck.hpp"
#include "os/paths.hpp"
#include "os/tools.hpp"

#include <nlohmann/json.hpp>

#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace malgrind;
using namespace malgrind::host;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

AllocRecord make_alloc(std::uint32_t t_ms, std::uint32_t addr, std::uint32_t size, std::vector<std::uint32_t> pcs) {
    return AllocRecord{.op = 0, .t_ms = t_ms, .addr = addr, .size = size, .pcs = std::move(pcs)};
}

AllocRecord make_free(std::uint32_t t_ms, std::uint32_t addr) {
    return AllocRecord{.op = 1, .t_ms = t_ms, .addr = addr, .size = 0, .pcs = {}};
}

LeakScanPart scan_part(std::uint16_t seq, std::uint32_t t_ms, bool last, std::uint32_t lost_total,
                       std::vector<LeakEntry> entries) {
    return LeakScanPart{.seq = seq, .t_ms = t_ms, .last = last, .blocks = 40, .reachable_bytes = 9000,
                        .lost_total = lost_total, .entries = std::move(entries)};
}

void add_scan(LeakTracker& tracker, std::uint16_t seq, std::uint32_t t_ms, std::vector<LeakEntry> entries) {
    const auto n = static_cast<std::uint32_t>(entries.size());
    tracker.add_scan(scan_part(seq, t_ms, true, n, std::move(entries)));
}

void empty_and_basic_alloc_free() {
    Symbolizer sym({}, {});
    LeakTracker tracker(sym);

    assert(json::parse(tracker.json()) ==
           json({{"leaks", json::array()}, {"scan", nullptr}, {"errors", json::array()}, {"dropped", 0},
                 {"live_bytes", 0}, {"live_allocs", 0}}));

    // Alloc + matching free clears live state; unmatched free is ignored cleanly.
    tracker.add_allocs({.seq = 1,
                        .records = {
                            make_alloc(100, 0x3f801000, 256, {0x400d1000, 0x400d2000}),
                            make_free(200, 0x3f801000),
                            make_free(250, 0x3f809999),
                        }});
    const auto after_free = json::parse(tracker.json());
    assert(after_free["live_bytes"] == 0 && after_free["live_allocs"] == 0);

    // Scrubbing back before the free (at_ms = 150) reveals the live allocation. Live is not a leak without a scan.
    const auto before_free = json::parse(tracker.json(150ms));
    assert(before_free["live_bytes"] == 256 && before_free["live_allocs"] == 1 && before_free["leaks"].empty());
}

void a_leak_needs_two_scans_and_a_known_allocation() {
    Symbolizer sym({}, {});
    LeakTracker tracker(sym);
    tracker.add_allocs({.seq = 1,
                        .records = {
                            make_alloc(100, 0x1000, 128, {0x400d1000}),
                            make_alloc(150, 0x1100, 64, {0x400d1000}), // same call site as 0x1000
                            make_alloc(200, 0x2000, 64, {0x400d2000}),
                            make_alloc(300, 0x3000, 32, {0x400d3000}),
                        }});
    const LeakEntry a{0x1000, 128, 0, kLeakDefinite}, a2{0x1100, 64, 0, kLeakDefinite};
    const LeakEntry b{0x2000, 64, 0, kLeakIndirect}, untracked{0x9000, 16, 0, kLeakDefinite};
    const LeakEntry c{0x3000, 32, 0x3008, kLeakPossible};
    add_scan(tracker, 0, 1000, {a, a2, b, untracked});
    add_scan(tracker, 1, 6000, {a, a2, b, untracked, c}); // c is lost in this scan only

    // At 5 s there is one scan: nothing is confirmed yet.
    const auto first = json::parse(tracker.json(5000ms));
    assert(first["leaks"].empty() && first["scan"]["t_ms"] == 1000 && first["scan"]["confirmed"] == false);
    assert(first["scan"]["blocks"] == 40 && first["scan"]["reachable_bytes"] == 9000);

    const auto res = json::parse(tracker.json());
    assert(res["scan"]["t_ms"] == 6000 && res["scan"]["confirmed"] == true);
    assert(res["scan"]["lost"] == 5 && res["scan"]["untracked"] == 1);
    assert(res["live_allocs"] == 4);
    assert(res["leaks"].size() == 2); // c was lost once only; the untracked block has no stack
    // Definitely first: two blocks from one call site make one row.
    assert(res["leaks"][0]["kind"] == "definitely" && res["leaks"][0]["count"] == 2 && res["leaks"][0]["bytes"] == 192);
    assert(res["leaks"][0]["oldest_ms"] == 100 && res["leaks"][0]["stack"] == json::array({"0x400d1000"}));
    assert(res["leaks"][1]["kind"] == "indirectly" && res["leaks"][1]["bytes"] == 64);

    // c is lost in the next scan too: possibly lost sorts last.
    add_scan(tracker, 2, 11000, {a, a2, b, untracked, c});
    const auto later = json::parse(tracker.json());
    assert(later["leaks"].size() == 3 && later["leaks"][2]["kind"] == "possibly" && later["leaks"][2]["bytes"] == 32);

    // A block freed since the previous scan is no leak.
    tracker.add_allocs({.seq = 2, .records = {make_free(11500, 0x2000)}});
    add_scan(tracker, 3, 16000, {a, a2, c});
    const auto freed = json::parse(tracker.json());
    assert(freed["leaks"].size() == 2 && freed["live_allocs"] == 3);
}

void an_interior_pointer_to_an_aligned_block_is_no_leak() {
    Symbolizer sym({}, {});
    LeakTracker tracker(sym);
    // The agent scans [0x4000, +120); the allocation the program got (and keeps) is 0x4008.
    tracker.add_allocs({.seq = 1, .records = {make_alloc(100, 0x4008, 100, {0x400d1000})}});
    const LeakEntry e{0x4000, 120, 0x4008, kLeakPossible};
    add_scan(tracker, 0, 1000, {e});
    add_scan(tracker, 1, 6000, {e});
    assert(json::parse(tracker.json())["leaks"].empty());
}

void scans_arrive_in_parts_and_broken_ones_are_dropped() {
    Symbolizer sym({}, {});
    LeakTracker tracker(sym);
    tracker.add_allocs({.seq = 1, .records = {make_alloc(1, 0x1000, 8, {0x400d1000}), make_alloc(1, 0x2000, 8, {0x400d2000})}});
    const LeakEntry a{0x1000, 8, 0, kLeakDefinite}, b{0x2000, 8, 0, kLeakDefinite};

    tracker.add_scan(scan_part(0, 1000, false, 2, {a}));
    tracker.add_scan(scan_part(0, 1000, true, 2, {b})); // two parts, one scan
    tracker.add_scan(scan_part(1, 6000, false, 2, {a}));
    tracker.add_scan(scan_part(1, 6000, true, 2, {})); // a part went missing: 1 of 2 entries
    auto res = json::parse(tracker.json());
    assert(res["scan"]["t_ms"] == 1000 && res["leaks"].empty());

    tracker.add_scan(scan_part(2, 6000, false, 2, {a}));
    tracker.add_scan(scan_part(2, 6000, true, 2, {b}));
    res = json::parse(tracker.json());
    assert(res["scan"]["t_ms"] == 6000 && res["scan"]["confirmed"] == true && res["leaks"].size() == 2);
}

void errors_and_dropped_events() {
    Symbolizer sym({}, {});
    LeakTracker tracker(sym);

    tracker.add_error({1, 1000, kErrHeapCorrupt, 0x3ffb0000, "heap_check", {0x400d1000, 0x400d2000}});
    tracker.add_error({2, 2000, kErrEventsDropped, 7, "events", {}});
    tracker.add_error({3, 3000, kErrStackOverflow, 0x3ffb1234, "sensor", {0x400d3000}});
    tracker.add_error({4, 4000, kErrAllocFailed, 4096, "net", {0x400d4000}});
    tracker.add_error({5, 5000, 99, 42, "custom", {}});
    tracker.add_error({6, 6000, kErrEventsDropped, 5, "events", {}});

    const auto full = json::parse(tracker.json());
    assert(full["dropped"] == 12);
    assert(full["errors"].size() == 4);

    assert(full["errors"][0]["t_ms"] == 1000 && full["errors"][0]["code"] == kErrHeapCorrupt &&
           full["errors"][0]["kind"] == "heap_corrupt" && full["errors"][0]["arg"] == 0x3ffb0000 &&
           full["errors"][0]["name"] == "heap_check" &&
           full["errors"][0]["stack"] == json::array({"0x400d1fff", "0x400d1000"}));

    assert(full["errors"][1]["t_ms"] == 3000 && full["errors"][1]["code"] == kErrStackOverflow &&
           full["errors"][1]["kind"] == "stack_overflow" && full["errors"][1]["name"] == "sensor");

    assert(full["errors"][2]["t_ms"] == 4000 && full["errors"][2]["code"] == kErrAllocFailed &&
           full["errors"][2]["kind"] == "alloc_failed" && full["errors"][2]["arg"] == 4096);

    assert(full["errors"][3]["t_ms"] == 5000 && full["errors"][3]["code"] == 99 &&
           full["errors"][3]["kind"] == "unknown" && full["errors"][3]["stack"] == json::array());

    // Scrubbing to at_ms = 3500ms only emits errors up to 3500ms.
    const auto scrubbed = json::parse(tracker.json(3500ms));
    assert(scrubbed["errors"].size() == 2);
    assert(scrubbed["errors"][0]["kind"] == "heap_corrupt");
    assert(scrubbed["errors"][1]["kind"] == "stack_overflow");
    assert(scrubbed["dropped"] == 12);
}

void symbolized_inlined_and_allocator_frames() {
    const auto root = fs::canonical(fs::temp_directory_path()) / "malgrind_test_memcheck_sym";
    fs::remove_all(root);
    fs::create_directories(root);

    const fs::path tool = root / os::exe_name("addr2line");
    fs::copy_file(MALGRIND_FAKE_TOOL, tool, fs::copy_options::overwrite_existing);

    const fs::path elf = root / "fw.elf";
    {
        std::ofstream out(elf, std::ios::binary);
        // 0x400d1000 has two inlined frames (innermost first): helper_inline -> worker
        out << "0x400d1000=helper_inline\n";
        out << "0x400d1000=worker\n";
        out << "0x400d1fff=app_main\n";
        // the allocator sits at the leaf of what the agent's hook captures
        out << "0x400a0000=heap_caps_aligned_alloc_base\n";
        out << "0x400a0fff=heap_caps_malloc\n";
        out << "0x400a1fff=malloc\n";
        out << "0x400a2fff=app_work\n";
        out << "0x400a3fff=app_main\n";
    }

    Symbolizer sym(elf, tool);
    LeakTracker tracker(sym);

    const std::vector<std::uint32_t> inlined{0x400d1000, 0x400d2000};
    const std::vector<std::uint32_t> via_malloc{0x400a0000, 0x400a1000, 0x400a2000, 0x400a3000, 0x400a4000};
    tracker.add_allocs({.seq = 1,
                        .records = {
                            make_alloc(100, 0x3f801000, 128, inlined),
                            make_alloc(100, 0x3f802000, 64, via_malloc),
                        }});
    tracker.add_error({2, 35200, kErrAllocFailed, 512, "app", via_malloc});
    const LeakEntry a{0x3f801000, 128, 0, kLeakDefinite}, b{0x3f802000, 64, 0, kLeakDefinite};
    add_scan(tracker, 0, 1000, {a, b});
    add_scan(tracker, 1, 6000, {a, b});

    const auto res = json::parse(tracker.json());
    assert(res["leaks"].size() == 2);
    assert(res["leaks"][0]["stack"] == json::array({"app_main", "worker", "helper_inline"}));
    assert(res["leaks"][1]["stack"] == json::array({"app_main", "app_work"})); // malloc and below are gone
    assert(res["errors"].size() == 1 && res["errors"][0]["stack"] == json::array({"app_main", "app_work"}));
    assert(sym.stack_names(std::array<std::uint32_t, 2>{0x400d1000, 0x400d2000}) ==
           (std::vector<std::string>{"app_main", "worker", "helper_inline"}));

    fs::remove_all(root);
}

void scan_meta_regions_duration_and_truncation() {
    Symbolizer sym({}, {});
    LeakTracker tracker(sym);

    // Same call site allocates in both internal and external regions: must produce two distinct leak rows.
    tracker.add_allocs({.seq = 1,
                        .records = {
                            make_alloc(100, 0x3ffb1000, 128, {0x400d1000}),
                            make_alloc(120, 0x3c001000, 256, {0x400d1000}),
                        }});
    const LeakEntry internal_leak{0x3ffb1000, 128, 0, kLeakDefinite};
    const LeakEntry external_leak{0x3c001000, 256, 0, kLeakDefinite};

    add_scan(tracker, 10, 1000, {internal_leak, external_leak});
    add_scan(tracker, 11, 6000, {internal_leak, external_leak});

    // Backward compatibility before ScanMeta arrives: empty region, scan_us=0, lost_untruncated=lost.
    const auto no_meta = json::parse(tracker.json());
    assert(no_meta["scan"]["scan_us"] == 0);
    assert(no_meta["scan"]["lost_untruncated"] == 2);
    assert(no_meta["leaks"].size() == 1);
    assert(no_meta["leaks"][0]["region"] == "");

    // Wire round-trip of ScanMeta for seq 11.
    malgrind::ScanMeta raw{};
    raw.seq = 11;
    raw.scan_us = 3450;
    raw.regions_mask = (1u << kScanRegionInternal) | (1u << kScanRegionExternal);
    raw.lost_untruncated = 1500;
    raw.n_ranges = 2;
    raw.ranges[0] = {kScanRegionInternal, 0x3ffb0000u, 0x3ffc0000u};
    raw.ranges[1] = {kScanRegionExternal, 0x3c000000u, 0x3c400000u};

    std::uint8_t wire_buf[128]{};
    const std::size_t wire_n = encode_scan_meta(wire_buf, sizeof(wire_buf), raw);
    assert(wire_n > 0);
    FrameReader reader;
    const auto fed = reader.feed({wire_buf, wire_n});
    assert(fed.messages.size() == 1 && std::holds_alternative<malgrind::host::ScanMeta>(fed.messages[0]));
    tracker.add_scan_meta(std::get<malgrind::host::ScanMeta>(fed.messages[0]));

    const auto with_meta = json::parse(tracker.json());
    assert(with_meta["scan"]["scan_us"] == 3450);
    assert(with_meta["scan"]["lost"] == 2);
    assert(with_meta["scan"]["lost_untruncated"] == 1500);
    assert(with_meta["leaks"].size() == 2);
    assert(with_meta["leaks"][0]["region"] == "external" && with_meta["leaks"][0]["bytes"] == 256);
    assert(with_meta["leaks"][1]["region"] == "internal" && with_meta["leaks"][1]["bytes"] == 128);
}

void incremental_live_cache_parity_and_out_of_order() {
    Symbolizer sym({}, {});
    LeakTracker tracker(sym);

    tracker.add_allocs({.seq = 1,
                        .records = {
                            make_alloc(100, 0x1000, 100, {0x400d1000}),
                            make_alloc(200, 0x2000, 200, {0x400d2000}),
                        }});
    auto live1 = json::parse(tracker.json());
    auto hist1 = json::parse(tracker.json(200ms));
    assert(live1["live_bytes"] == 300 && live1["live_allocs"] == 2);
    assert(live1 == hist1);

    // Incremental append: overwrite 0x1000 and free 0x2000.
    tracker.add_allocs({.seq = 2,
                        .records = {
                            make_alloc(300, 0x1000, 150, {0x400d1000}),
                            make_free(400, 0x2000),
                            make_alloc(500, 0x3000, 50, {0x400d3000}),
                        }});
    auto live2 = json::parse(tracker.json());
    auto hist2 = json::parse(tracker.json(500ms));
    assert(live2["live_bytes"] == 200 && live2["live_allocs"] == 2);
    assert(live2 == hist2);

    // Out-of-order insertion (t_ms = 250 < 500): must reset cache and match full replay.
    tracker.add_allocs({.seq = 3, .records = {make_free(250, 0x1000), make_alloc(260, 0x4000, 75, {0x400d4000})}});
    auto live3 = json::parse(tracker.json());
    auto hist3 = json::parse(tracker.json(500ms));
    assert(live3["live_bytes"] == 275 && live3["live_allocs"] == 3);
    assert(live3 == hist3);
}

} // namespace

int main() {
    empty_and_basic_alloc_free();
    a_leak_needs_two_scans_and_a_known_allocation();
    an_interior_pointer_to_an_aligned_block_is_no_leak();
    scans_arrive_in_parts_and_broken_ones_are_dropped();
    errors_and_dropped_events();
    symbolized_inlined_and_allocator_frames();
    scan_meta_regions_duration_and_truncation();
    incremental_live_cache_parity_and_out_of_order();
    std::puts("memcheck ok");
}
