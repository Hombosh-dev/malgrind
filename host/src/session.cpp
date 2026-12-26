#include "session.hpp"

#include "discover.hpp"
#include "families/family.hpp"
#include "os/paths.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <variant>

namespace fs = std::filesystem;

namespace malgrind::host {

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

std::uint32_t saturating_add_u32(std::uint32_t a, std::uint32_t b) {
    const std::uint64_t sum = static_cast<std::uint64_t>(a) + static_cast<std::uint64_t>(b);
    return sum > 0xffffffffull ? 0xffffffffu : static_cast<std::uint32_t>(sum);
}

std::string large_run_notice(std::uint64_t threshold_bytes, std::uint64_t current_bytes) {
    if (threshold_bytes >= 1024ull * 1024) {
        return std::format("this run has reached {} MB on disk", current_bytes / (1024ull * 1024));
    }
    if (threshold_bytes >= 1024ull) {
        return std::format("this run has reached {} KB on disk", current_bytes / 1024ull);
    }
    return std::format("this run has reached {} bytes on disk", current_bytes);
}
} // namespace

Session::Session(Emit emit, fs::path elf, fs::path project, bool search_elf, fs::path home)
    : emit_(std::move(emit)),
      elf_(std::move(elf)),
      project_(std::move(project)),
      search_elf_(search_elf),
      home_(std::move(home)) {}

std::unique_ptr<Session> Session::live(std::unique_ptr<ByteSource> source, RunWriter writer, fs::path elf,
                                       fs::path project, Emit emit, std::uint64_t large_run_bytes, fs::path home) {
    std::unique_ptr<Session> s(
        new Session(std::move(emit), std::move(elf), std::move(project), true, std::move(home)));
    const auto m = writer.meta();
    s->run_id_ = m.id;
    s->desired_rate_hz_ = m.settings
        ? static_cast<std::uint16_t>(std::min(m.settings->rate_hz, 65535u))
        : std::uint16_t{0};
    s->writer_.emplace(std::move(writer));
    s->large_run_bytes_ = large_run_bytes;
    s->active_source_ = source.get();
    s->live_ = true;
    s->thread_ = std::thread([raw = s.get(), src = std::move(source)]() mutable { raw->read_loop(std::move(src)); });
    return s;
}

std::unique_ptr<Session> Session::replay(const RunStore& store, std::string_view id, Emit emit, fs::path home) {
    const auto meta = store.get(id);
    if (!meta) return nullptr;
    std::unique_ptr<Session> s(new Session(std::move(emit), store.elf(id), {}, false, std::move(home)));
    s->run_id_ = meta->id;
    for (const auto& chunk : store.chunks(id)) s->on_bytes(chunk.bytes, Aggregator::Ms{chunk.t_ms});
    return s;
}

Session::~Session() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

std::optional<RunMeta> Session::update_meta(const std::optional<std::string>& name,
                                            const std::optional<std::string>& notes) {
    if (!writer_) return std::nullopt;
    return writer_->update(name, notes);
}

void Session::notice(std::string text) const { emit_({{"event", "notice"}, {"text", std::move(text)}}); }

void Session::record(const std::function<void(RunWriter&)>& fn) {
    if (!writer_ || !recording_) return;
    try {
        fn(*writer_);
    } catch (const std::exception& e) {
        recording_ = false;
        notice(std::format("cannot record this run any more: {}", e.what()));
    }
}

void Session::read_loop(std::unique_ptr<ByteSource> source) {
    std::unique_ptr<ByteSource> owned = std::move(source);
    struct SourceClear {
        Session& session;
        ~SourceClear() {
            std::scoped_lock lock(session.source_mutex_);
            session.active_source_ = nullptr;
            session.live_ = false;
        }
    } clear_guard{*this};
    {
        std::scoped_lock lock(source_mutex_);
        active_source_ = owned.get();
    }

    const auto start = Clock::now();
    auto elapsed = [&] { return std::chrono::duration_cast<Aggregator::Ms>(Clock::now() - start); };
    std::array<std::uint8_t, 4096> buf;
    bool hinted = false;
    bool warned_large = false;
    bool ended = false;
    while (!stop_) {
        const auto n = owned ? owned->read(buf) : std::nullopt;
        if (!n) {
            ended = true;
            break;
        }
        if (*n == 0) {
            if (!ready_ && !hinted && elapsed() > 5s) {
                hinted = true;
                notice("no malgrind frames yet: is the agent running on the board, and is the baud rate right?");
            }
            continue;
        }
        const auto t = elapsed();
        const std::span bytes(buf.data(), *n);
        record([&](RunWriter& w) { w.append(static_cast<std::uint32_t>(t.count()), bytes); }); // on disk before it is decoded
        on_bytes(bytes, t);
        if (!warned_large && recording_ && large_run_bytes_ > 0 && writer_ && writer_->bytes() >= large_run_bytes_) {
            warned_large = true;
            notice(large_run_notice(large_run_bytes_, writer_->bytes()));
        }
    }
    record([&](RunWriter& w) { w.finish(static_cast<std::uint64_t>(elapsed().count())); });
    const std::string source_err = (ended && owned) ? owned->last_error() : std::string{};
    {
        std::scoped_lock lock(source_mutex_);
        active_source_ = nullptr;
        live_ = false;
    }
    if (ended) {
        if (!source_err.empty()) notice(source_err);
        emit_({{"event", "ended"}, {"run", run_id_}, {"reason", "eof"}});
    }
}

void Session::bump_target_epoch() {
    target_epoch_ms_ = max_adjusted_target_ms_;
    for (auto& last : last_raw_target_ms_) last.reset();
}

std::uint32_t Session::normalize_target_ms(TargetStream stream, std::uint32_t raw_t_ms) {
    constexpr std::uint32_t kResetJumpMs = 5000;
    auto& last = last_raw_target_ms_[static_cast<std::size_t>(stream)];
    if (last && raw_t_ms < *last && (*last - raw_t_ms) > kResetJumpMs) {
        bump_target_epoch();
    }
    last = last ? std::max(*last, raw_t_ms) : raw_t_ms;
    const std::uint32_t adjusted = saturating_add_u32(target_epoch_ms_, raw_t_ms);
    max_adjusted_target_ms_ = std::max(max_adjusted_target_ms_, adjusted);
    return adjusted;
}

void Session::on_bytes(std::span<const std::uint8_t> bytes, Aggregator::Ms t) {
    auto res = reader_.feed(bytes);
    if (!res.text.empty()) emit_({{"event", "log"}, {"text", std::move(res.text)}});
    for (auto& msg : res.messages) {
        std::visit(
            [&](auto& m) {
                using T = std::decay_t<decltype(m)>;
                if constexpr (std::is_same_v<T, Hello>) {
                    const bool hello_reset =
                        saw_hello_.exchange(true) && last_hello_seq_ && m.seq < *last_hello_seq_;
                    last_hello_seq_ = m.seq;
                    if (hello_reset) bump_target_epoch();

                    const std::uint32_t merged_caps = m.caps | observed_caps_.load();
                    caps_.store(merged_caps);
                    agent_state_.store(m.state);
                    agent_ver_.store(m.agent_ver);
                    if (!ready_) {
                        setup_target(m.arch, m.ncores, m.cpu_hz, m.rate_hz, merged_caps, m.state, m.agent_ver);
                    } else if (auto* agg = ready_.load()) {
                        agg->set_target(m.arch, m.ncores, m.cpu_hz, m.rate_hz);
                        agg->set_agent_status(merged_caps, m.state);
                    }
                    if (m.state != 0) {
                        needs_start_.store(true);
                    } else if (live_ && want_sampling_.load() && needs_start_.exchange(false)) {
                        const std::uint32_t default_analyses =
                            m.caps & (kCapSamples | kCapHeap | kCapTasks | kCapAllocs | kCapErrors);
                        const std::uint32_t wanted = desired_analyses_.load();
                        (void)send_command(
                            Command{kCmdStart, desired_rate_hz_.load(), wanted != 0 ? wanted : default_analyses});
                    }
                } else if constexpr (std::is_same_v<T, HeapStats>) {
                    m.t_ms = normalize_target_ms(TargetStream::Heap, m.t_ms);
                    observed_caps_.fetch_or(kCapHeap);
                    const std::uint32_t updated_caps = caps_.fetch_or(kCapHeap) | kCapHeap;
                    heap_series_.add(std::move(m));
                    if (auto* agg = ready_.load()) agg->set_agent_status(updated_caps, agent_state_.load());
                } else if constexpr (std::is_same_v<T, TaskStats>) {
                    m.t_ms = normalize_target_ms(TargetStream::Tasks, m.t_ms);
                    observed_caps_.fetch_or(kCapTasks);
                    const std::uint32_t updated_caps = caps_.fetch_or(kCapTasks) | kCapTasks;
                    task_table_.add(std::move(m));
                    if (auto* agg = ready_.load()) agg->set_agent_status(updated_caps, agent_state_.load());
                } else if constexpr (std::is_same_v<T, AllocBatch>) {
                    for (auto& rec : m.records) {
                        rec.t_ms = normalize_target_ms(TargetStream::Allocs, rec.t_ms);
                    }
                    observed_caps_.fetch_or(kCapAllocs);
                    const std::uint32_t updated_caps = caps_.fetch_or(kCapAllocs) | kCapAllocs;
                    ensure_memcheck();
                    memcheck_->add_allocs(m);
                    if (auto* agg = ready_.load()) agg->set_agent_status(updated_caps, agent_state_.load());
                } else if constexpr (std::is_same_v<T, LeakScanPart>) {
                    m.t_ms = normalize_target_ms(TargetStream::Scan, m.t_ms);
                    observed_caps_.fetch_or(kCapAllocs);
                    const std::uint32_t updated_caps = caps_.fetch_or(kCapAllocs) | kCapAllocs;
                    ensure_memcheck();
                    memcheck_->add_scan(m);
                    if (auto* agg = ready_.load()) agg->set_agent_status(updated_caps, agent_state_.load());
                } else if constexpr (std::is_same_v<T, ScanMeta>) {
                    observed_caps_.fetch_or(kCapAllocs);
                    const std::uint32_t updated_caps = caps_.fetch_or(kCapAllocs) | kCapAllocs;
                    ensure_memcheck();
                    memcheck_->add_scan_meta(m);
                    if (auto* agg = ready_.load()) agg->set_agent_status(updated_caps, agent_state_.load());
                } else if constexpr (std::is_same_v<T, AgentError>) {
                    m.t_ms = normalize_target_ms(TargetStream::Errors, m.t_ms);
                    observed_caps_.fetch_or(kCapErrors);
                    const std::uint32_t updated_caps = caps_.fetch_or(kCapErrors) | kCapErrors;
                    ensure_memcheck();
                    memcheck_->add_error(m);
                    if (auto* agg = ready_.load()) agg->set_agent_status(updated_caps, agent_state_.load());
                }
            },
            msg);
    }
    for (auto& frame : res.frames) {
        needs_start_.store(true);
        observed_caps_.fetch_or(kCapSamples);
        const std::uint32_t updated_caps = caps_.fetch_or(kCapSamples) | kCapSamples;
        if (!saw_hello_) agent_state_.store(1);
        if (!ready_) {
            setup_target(frame.arch, frame.ncores, frame.cpu_hz, frame.rate_hz, updated_caps, agent_state_.load(),
                         agent_ver_.load());
        } else if (auto* agg = ready_.load()) {
            agg->set_agent_status(updated_caps, agent_state_.load());
        }
        ready_.load()->add(std::move(frame), t);
    }
}

void Session::ensure_memcheck() {
    if (!symbols_) symbols_.emplace(fs::path{}, fs::path{}, std::vector<ExtraElf>{});
    if (!memcheck_) {
        memcheck_.emplace(*symbols_);
        memcheck_ready_.store(&*memcheck_, std::memory_order_release);
    }
}

void Session::setup_target(Arch arch, std::uint8_t ncores, std::uint32_t cpu_hz, std::uint16_t rate_hz,
                           std::uint32_t caps, std::uint8_t state, std::uint16_t agent_ver) {
    fs::path elf = elf_;
    // Only inside a project the caller named: the working directory of a GUI app is arbitrary, and an ELF of another
    // firmware would label every address with a wrong function.
    if (elf.empty() && search_elf_ && !project_.empty()) {
        if (const auto found = find_elf(arch, project_, project_)) elf = *found;
    }
    if (elf.empty()) {
        notice(std::format("no {} firmware ELF found: functions show as raw addresses", arch_name(arch)));
    }
    const auto tool = find_addr2line(arch, home_);
    if (!elf.empty() && tool.empty())
        notice(std::format("no addr2line found for {}: functions show as raw addresses", arch_name(arch)));
    std::vector<ExtraElf> extras;
    if (const Family* family = family_for_arch(arch)) {
        const fs::path sym_home = home_.empty() ? os::home_dir() : home_;
        extras = family->extra_symbol_files(sym_home, arch, elf);
    }
    if (!symbols_) {
        symbols_.emplace(elf, tool, std::move(extras));
    } else {
        symbols_->configure(elf, tool, std::move(extras));
    }
    if (!memcheck_) {
        memcheck_.emplace(*symbols_);
        memcheck_ready_.store(&*memcheck_, std::memory_order_release);
    } else {
        memcheck_->resymbolize();
    }
    aggregator_.emplace(*symbols_);
    aggregator_->set_target(arch, ncores, cpu_hz, rate_hz);
    aggregator_->set_agent_status(caps, state);
    record([&](RunWriter& w) {
        w.set_target(arch, ncores, cpu_hz / 1e6);
        if (!elf.empty() && search_elf_) w.set_elf(elf);
    });
    emit_({{"event", "target"},
           {"arch", std::string(arch_name(arch))},
           {"ncores", ncores},
           {"cpu_mhz", cpu_hz / 1e6},
           {"elf", elf.empty() ? nlohmann::json(nullptr) : nlohmann::json(os::to_utf8(elf))},
           {"caps", caps},
           {"state", state},
           {"agent_ver", agent_ver}});
    ready_ = &*aggregator_; // last: queries from other threads only see a complete setup
}

bool Session::send_command(const Command& cmd) {
    std::scoped_lock lock(source_mutex_);
    if (!live_ || stop_ || !active_source_) return false;
    const auto bytes = encode_command(cmd);
    return active_source_->write(bytes);
}

bool Session::agent_start(std::uint16_t rate_hz, std::uint32_t analyses) {
    desired_rate_hz_.store(rate_hz);
    desired_analyses_.store(analyses);
    want_sampling_.store(true);
    needs_start_.store(false);
    return send_command(Command{kCmdStart, rate_hz, analyses});
}

bool Session::agent_scan() {
    return send_command(Command{kCmdScan, 0, 0});
}

bool Session::agent_stop() {
    want_sampling_.store(false);
    needs_start_.store(false);
    return send_command(Command{kCmdStop, 0, 0});
}

std::string Session::memory_json(Aggregator::Ms window, std::optional<Aggregator::Ms> at) const {
    return heap_series_.json(window, at);
}

std::string Session::tasks_json(Aggregator::Ms window, std::optional<Aggregator::Ms> at) const {
    return task_table_.json(window, at);
}

std::string Session::memcheck_json(std::optional<Aggregator::Ms> at) const {
    const auto* mc = memcheck_ready_.load(std::memory_order_acquire);
    return mc ? mc->json(at) : R"({"leaks":[],"scan":null,"errors":[],"dropped":0,"live_bytes":0,"live_allocs":0})";
}

std::optional<std::string> Session::snapshot(std::optional<unsigned> core, Aggregator::Ms window,
                                             std::optional<Aggregator::Ms> at) const {
    const auto* agg = ready_.load();
    return agg ? std::optional(agg->snapshot_json(core, window, at)) : std::nullopt;
}

std::optional<std::string> Session::functions(std::optional<unsigned> core, Aggregator::Ms window,
                                              std::optional<Aggregator::Ms> at, std::string_view focus) const {
    const auto* agg = ready_.load();
    return agg ? std::optional(agg->functions_json(core, window, at, focus)) : std::nullopt;
}

std::optional<std::string> Session::folded(std::optional<unsigned> core, Aggregator::Ms window,
                                           std::optional<Aggregator::Ms> at) const {
    const auto* agg = ready_.load();
    return agg ? std::optional(agg->folded(core, window, at)) : std::nullopt;
}

std::optional<std::string> Session::speedscope_json(std::string_view name, std::optional<unsigned> core,
                                                    Aggregator::Ms window, std::optional<Aggregator::Ms> at) const {
    const auto* agg = ready_.load();
    return agg ? std::optional(agg->speedscope_json(name, core, window, at)) : std::nullopt;
}

bool Session::has_samples(std::optional<unsigned> core, Aggregator::Ms window,
                          std::optional<Aggregator::Ms> at) const {
    const auto* agg = ready_.load();
    return agg && agg->has_samples(core, window, at);
}

std::vector<NamedStack> Session::named_stacks(std::optional<unsigned> core) const {
    const auto* agg = ready_.load();
    return agg ? agg->named_stacks(core, Aggregator::Ms{0}, std::nullopt) : std::vector<NamedStack>{};
}

} // namespace malgrind::host
