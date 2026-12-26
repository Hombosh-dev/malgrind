#include "serve.hpp"

#include "boards.hpp"
#include "devices.hpp"
#include "diff.hpp"
#include "discover.hpp"
#include "github.hpp"
#include "openocd_source.hpp"
#include "ops.hpp"
#include "os/access.hpp"
#include "os/paths.hpp"
#include "os/process.hpp"
#include "os/tools.hpp"
#include "plan.hpp"
#include "pio.hpp"
#include "probe_config.hpp"
#include "projects.hpp"
#include "setup.hpp"
#include "session.hpp"
#include "source.hpp"
#include "store.hpp"
#include "wire.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace fs = std::filesystem;

namespace malgrind::host {

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

constexpr const char* kVersion = MALGRIND_VERSION; // from the VERSION file, see host/CMakeLists.txt
std::string str_arg(const json& req, const char* key) {
    if (!req.contains(key) || !req[key].is_string()) throw std::runtime_error(std::string("missing argument: ") + key);
    return req[key].get<std::string>();
}

std::optional<std::string> opt_str_arg(const json& req, const char* key) {
    if (!req.contains(key) || !req[key].is_string()) return std::nullopt;
    return req[key].get<std::string>();
}

unsigned opt_baud_arg(const json& req) {
    if (!req.contains("baud") || req["baud"].is_null()) return 0;
    if (!req["baud"].is_number_unsigned()) throw std::runtime_error("invalid argument: baud");
    const unsigned baud = req["baud"].get<unsigned>();
    if (baud != 0 && !is_supported_baud(baud)) {
        throw std::runtime_error(std::format("unsupported baud rate: {}", baud));
    }
    return baud;
}

struct QueryWindow {
    std::optional<unsigned> core;
    Aggregator::Ms window;
    std::optional<Aggregator::Ms> at;
};

QueryWindow parse_query_window(const json& req, long long default_window_s) {
    QueryWindow q{{}, std::chrono::seconds(default_window_s), std::nullopt};
    if (req.contains("core") && !req["core"].is_null()) {
        if (!req["core"].is_number_unsigned()) throw std::runtime_error("invalid argument: core");
        q.core = req["core"].get<unsigned>();
    }
    if (req.contains("window_s") && !req["window_s"].is_null()) {
        if (!req["window_s"].is_number_integer()) throw std::runtime_error("invalid argument: window_s");
        const auto window_s = req["window_s"].get<long long>();
        if (window_s < 0) throw std::runtime_error("invalid argument: window_s must be non-negative");
        q.window = std::chrono::seconds(window_s);
    }
    if (req.contains("at_ms") && !req["at_ms"].is_null()) {
        if (!req["at_ms"].is_number()) throw std::runtime_error("invalid argument: at_ms");
        q.at = Aggregator::Ms(req["at_ms"].get<long long>());
    }
    return q;
}

std::string device_arg(const json& req) {
    if (const auto dev = opt_str_arg(req, "device")) return *dev;
    if (const auto port = opt_str_arg(req, "port")) return *port;
    throw std::runtime_error("missing argument: device");
}

int base64_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

std::vector<std::uint8_t> decode_base64(std::string_view in) {
    if (in.size() % 4 != 0) throw std::runtime_error("invalid base64: length must be a multiple of 4");
    if (in.empty()) return {};
    std::vector<std::uint8_t> out;
    out.reserve((in.size() / 4) * 3);
    for (std::size_t i = 0; i < in.size(); i += 4) {
        const bool last = (i + 4 == in.size());
        const int v0 = base64_value(static_cast<unsigned char>(in[i]));
        const int v1 = base64_value(static_cast<unsigned char>(in[i + 1]));
        if (v0 < 0 || v1 < 0) throw std::runtime_error("invalid base64 character");

        const char c2 = in[i + 2];
        const char c3 = in[i + 3];
        if (c2 == '=') {
            if (!last || c3 != '=') throw std::runtime_error("invalid base64 padding");
            out.push_back(static_cast<std::uint8_t>((v0 << 2) | (v1 >> 4)));
            continue;
        }
        const int v2 = base64_value(static_cast<unsigned char>(c2));
        if (v2 < 0) throw std::runtime_error("invalid base64 character");
        out.push_back(static_cast<std::uint8_t>((v0 << 2) | (v1 >> 4)));
        out.push_back(static_cast<std::uint8_t>(((v1 & 0x0f) << 4) | (v2 >> 2)));
        if (c3 == '=') {
            if (!last) throw std::runtime_error("invalid base64 padding");
            continue;
        }
        const int v3 = base64_value(static_cast<unsigned char>(c3));
        if (v3 < 0) throw std::runtime_error("invalid base64 character");
        out.push_back(static_cast<std::uint8_t>(((v2 & 0x03) << 6) | v3));
    }
    return out;
}

void write_binary_file(const std::string& path_utf8, std::span<const char> bytes) {
    if (path_utf8.empty()) throw std::runtime_error("missing argument: path");
    std::ofstream out(os::from_utf8(path_utf8), std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot open file for writing: " + path_utf8);
    if (!bytes.empty()) out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.flush();
    if (!out) throw std::runtime_error("failed to write file: " + path_utf8);
}

class Server {
public:
    Server(std::ostream& out, ServeOptions options)
        : out_(out), options_(std::move(options)), store_(options_.data_dir), projects_(options_.projects_dir) {}

    int run(std::istream& in) {
        for (std::string line; std::getline(in, line);)
            if (!line.empty()) handle_line(line);
        // The app is gone. A build that is still running is waited for first: it may start a run when it finishes,
        // and that run must be closed too. ponytail: kill pio's process group if waiting proves too slow.
        if (worker_.joinable()) worker_.join();
        set_session(nullptr); // closes the live run so it keeps its length
        return 0;
    }

private:
    // ---- output: one line per object, never interleaved ---------------------------------------------------------
    void send(const json& j) {
        std::scoped_lock lock(out_mutex_);
        // the board's console text is not always UTF-8 (boot ROM at another baud rate): replace, never throw
        out_ << j.dump(-1, ' ', false, json::error_handler_t::replace) << '\n' << std::flush;
    }
    void reply(const json& id, json result) { send({{"id", id}, {"ok", true}, {"result", std::move(result)}}); }
    void reply_raw(const json& id, const std::string& result) { // result is JSON text already: no parse and dump of a big tree
        std::scoped_lock lock(out_mutex_);
        out_ << R"({"id":)" << id.dump() << R"(,"ok":true,"result":)" << result << "}\n" << std::flush;
    }
    void fail(const json& id, const std::string& message) { send({{"id", id}, {"ok", false}, {"error", message}}); }
    Emit emitter() { return [this](const json& event) { send(event); }; }

    // ---- the session being shown (live, ended, or opened from history) ------------------------------------------
    std::shared_ptr<Session> current() {
        std::scoped_lock lock(session_mutex_);
        return session_;
    }
    void set_session(std::shared_ptr<Session> next) {
        {
            std::scoped_lock lock(session_mutex_);
            std::swap(session_, next);
        }
        // `next` (the old session) is released here, outside the lock: closing a live run waits for its reader thread
    }
    bool live() {
        const auto s = current();
        return s && s->live();
    }

    // ---- requests ----------------------------------------------------------------------------------------------------
    void handle_line(const std::string& line) {
        const auto req = json::parse(line, nullptr, false);
        if (!req.is_object()) {
            send({{"id", nullptr}, {"ok", false}, {"error", "malformed JSON: expected one JSON object per line"}});
            return;
        }
        const json id = req.contains("id") ? req["id"] : json(nullptr);
        try {
            const auto cmd = str_arg(req, "cmd");
            if (cmd == "snapshot" || cmd == "functions" || cmd == "memory" || cmd == "tasks" || cmd == "memcheck") {
                return reply_raw(id, query(cmd, req));
            }
            if (cmd == "new_run" || cmd == "remove_agent" || cmd == "chip_id" || cmd == "project_add" || cmd == "install_pio" || cmd == "grant_access") return run_long(id, cmd, req);
            reply(id, command(cmd, req));
        } catch (const std::exception& e) {
            fail(id, e.what());
        }
    }

    json command(const std::string& cmd, const json& req) {
        if (cmd == "hello") {
            const auto pio = find_pio(options_.home);
            return {{"version", kVersion}, {"data_dir", os::to_utf8(options_.data_dir)}, {"pio", pio ? json(os::to_utf8(*pio)) : json(nullptr)}};
        }
        if (cmd == "devices") return devices_command();
        if (cmd == "probe") return probe(req);
        if (cmd == "methods") return methods_command(req);
        if (cmd == "project") {
            std::string why;
            const auto project = read_project(os::from_utf8(str_arg(req, "dir")), why);
            if (!project) throw std::runtime_error(why);
            return {{"dir", os::to_utf8(project->dir)}, {"envs", project->envs}, {"default_env", project->default_env}};
        }
        if (cmd == "run_plan") return run_plan(req);
        if (cmd == "setup") return setup_info();
        if (cmd == "projects") return list_projects();
        if (cmd == "project_update") return update_project(req);
        if (cmd == "project_remove") {
            const auto id = str_arg(req, "project");
            if (!projects_.remove(id)) throw std::runtime_error("no such project: " + id);
            return json::object();
        }
        if (cmd == "attach") return attach(req);
        if (cmd == "probe_run") return probe_run(req);
        if (cmd == "agent_start") return agent_start_command(req);
        if (cmd == "agent_stop") return agent_stop_command();
        if (cmd == "agent_scan") return agent_scan_command();
        if (cmd == "stop") {
            set_session(nullptr);
            return json::object();
        }
        if (cmd == "runs") {
            const auto cur = current();
            auto runs = json::array();
            for (const auto& meta : store_.list()) {
                json run = meta;
                if (cur && cur->live() && cur->run_id() == meta.id) run["live"] = true;
                runs.push_back(std::move(run));
            }
            return runs;
        }
        if (cmd == "open") {
            if (live()) throw std::runtime_error("stop the live run first");
            const auto id = str_arg(req, "run");
            auto session = Session::replay(store_, id, emitter(), options_.home);
            if (!session) throw std::runtime_error("no such run: " + id);
            set_session(std::move(session));
            return {{"run", *store_.get(id)}};
        }
        if (cmd == "update") {
            const auto id = str_arg(req, "run");
            const auto name = opt_str_arg(req, "name");
            const auto notes = opt_str_arg(req, "notes");
            std::optional<RunMeta> meta;
            if (const auto cur = current(); cur && cur->run_id() == id) {
                meta = cur->update_meta(name, notes);
            }
            if (!meta) meta = store_.update(id, name, notes);
            if (!meta) throw std::runtime_error("no such run: " + id);
            return *meta;
        }
        if (cmd == "delete") {
            const auto id = str_arg(req, "run");
            if (const auto cur = current(); cur && cur->run_id() == id) throw std::runtime_error("this run is open: close it first");
            if (!store_.remove(id)) throw std::runtime_error("no such run: " + id);
            return json::object();
        }
        if (cmd == "diff") {
            const auto a = str_arg(req, "a");
            const auto b = str_arg(req, "b");
            std::optional<unsigned> core;
            if (req.contains("core") && req["core"].is_number_unsigned()) core = req["core"].get<unsigned>();
            return diff_runs(store_, a, b, core, options_.home);
        }
        if (cmd == "export") return export_command(req);
        if (cmd == "write_file") return write_file_command(req);
        throw std::runtime_error("unknown command: " + cmd);
    }

    json export_command(const json& req) {
        const auto format = str_arg(req, "format");
        if (format != "folded" && format != "speedscope")
            throw std::runtime_error("unknown export format: " + format);
        const auto path = str_arg(req, "path");
        if (path.empty()) throw std::runtime_error("missing argument: path");

        const auto q = parse_query_window(req, 0);

        if (req.contains("run") && !req["run"].is_null() && !req["run"].is_string())
            throw std::runtime_error("invalid argument: run");
        const auto run_arg = opt_str_arg(req, "run");
        const auto cur = current();
        std::shared_ptr<Session> sess;
        if (!run_arg || run_arg->empty()) {
            if (!cur) throw std::runtime_error("no run is open");
            sess = cur;
        } else if (cur && cur->run_id() == *run_arg) {
            sess = cur;
        } else {
            sess = Session::replay(store_, *run_arg, [](const json&) {}, options_.home);
            if (!sess) throw std::runtime_error("no such run: " + *run_arg);
        }

        if (!sess->has_samples(q.core, q.window, q.at))
            throw std::runtime_error("no samples to export");

        const auto meta = store_.get(sess->run_id());
        const std::string display_name = (meta && !meta->name.empty()) ? meta->name : sess->run_id();
        const auto data = format == "folded"
            ? sess->folded(q.core, q.window, q.at)
            : sess->speedscope_json(display_name, q.core, q.window, q.at);
        if (!data || data->empty()) throw std::runtime_error("no samples to export");

        write_binary_file(path, std::span<const char>(data->data(), data->size()));
        return {{"bytes", data->size()}};
    }

    json write_file_command(const json& req) {
        const auto path = str_arg(req, "path");
        const auto b64 = str_arg(req, "base64");
        const auto bytes = decode_base64(b64);
        const std::span<const char> data = bytes.empty()
            ? std::span<const char>{}
            : std::span<const char>(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        write_binary_file(path, data);
        return {{"bytes", bytes.size()}};
    }

    // snapshot, functions, memory, tasks, and memcheck answer with the aggregator/series/memcheck JSON text directly
    std::string query(const std::string& cmd, const json& req) {
        const auto q = parse_query_window(req, 10);
        const auto session = current();
        if (cmd == "snapshot") {
            auto result = session ? session->snapshot(q.core, q.window, q.at) : std::nullopt;
            return result ? *result : R"({"tree":null})";
        }
        if (cmd == "memory") {
            return session ? session->memory_json(q.window, q.at) : R"({"regions":[]})";
        }
        if (cmd == "tasks") {
            return session ? session->tasks_json(q.window, q.at) : R"({"tasks":[]})";
        }
        if (cmd == "memcheck") {
            return session ? session->memcheck_json(q.at) : R"({"leaks":[],"scan":null,"errors":[],"dropped":0,"live_bytes":0,"live_allocs":0})";
        }
        auto result =
            session ? session->functions(q.core, q.window, q.at, opt_str_arg(req, "focus").value_or("")) : std::nullopt;
        return result ? *result : R"({"functions":[]})";
    }

    json agent_start_command(const json& req) {
        std::uint16_t rate_hz = 0;
        if (req.contains("rate_hz") && !req["rate_hz"].is_null()) {
            if (!req["rate_hz"].is_number_integer()) throw std::runtime_error("invalid argument: rate_hz");
            const auto v = req["rate_hz"].get<long long>();
            if (v < 0 || v > 65535) throw std::runtime_error("invalid argument: rate_hz out of range");
            rate_hz = static_cast<std::uint16_t>(v);
        }
        std::uint32_t analyses = 0;
        if (req.contains("analyses") && !req["analyses"].is_null()) {
            if (!req["analyses"].is_number_integer()) throw std::runtime_error("invalid argument: analyses");
            const auto v = req["analyses"].get<long long>();
            if (v < 0 || v > 0xffffffffll) throw std::runtime_error("invalid argument: analyses out of range");
            analyses = static_cast<std::uint32_t>(v);
        }
        const auto session = current();
        if (!session || !session->live() || !session->agent_start(rate_hz, analyses)) {
            throw std::runtime_error("no run is live");
        }
        return json::object();
    }

    json agent_scan_command() {
        const auto session = current();
        if (!session || !session->live() || !session->agent_scan()) {
            throw std::runtime_error("no run is live");
        }
        return json::object();
    }

    json agent_stop_command() {
        const auto session = current();
        if (!session || !session->live() || !session->agent_stop()) {
            throw std::runtime_error("no run is live");
        }
        return json::object();
    }

    Device resolve_any_device(const std::string& ref) const {
        const auto now = options_.devices ? options_.devices() : list_devices();
        const auto dev = resolve_device(ref, now);
        if (!dev) throw std::runtime_error(std::format("device {} is not plugged in", ref));
        return *dev;
    }

    Device resolve_serial(const std::string& ref) const {
        const auto dev = resolve_any_device(ref);
        if (dev.kind != DeviceKind::Serial) throw std::runtime_error(std::format("device {} is not a serial port", ref));
        return dev;
    }

    Device resolve_probe(const std::string& ref) const {
        const auto dev = resolve_any_device(ref);
        if (dev.kind != DeviceKind::Probe) throw std::runtime_error(std::format("device {} is not a debug probe", ref));
        return dev;
    }

    static json methods_json(const std::vector<Method>& list) {
        json out = json::array();
        for (const auto& m : list) out.push_back({{"id", m.id}, {"available", m.available}, {"why", m.why}});
        return out;
    }

    static json probe_targets_json(const std::vector<ProbeTargetOption>& targets) {
        json out = json::array();
        for (const auto& opt : targets) out.push_back({{"cfg", opt.cfg}, {"label", opt.label}});
        return out;
    }

    static json telemetry_options_json(const std::vector<TelemetryTransportOption>& options) {
        json out = json::array();
        for (const auto& opt : options) {
            out.push_back({{"id", opt.id},
                           {"label", opt.label},
                           {"supports_baud", opt.supports_baud},
                           {"supports_pins", opt.supports_pins},
                           {"max_gpio", opt.max_gpio}});
        }
        return out;
    }

    static json supported_bauds_json() {
        json out = json::array();
        for (const unsigned b : kSupportedBauds) out.push_back(b);
        return out;
    }

    static json openocd_status_json(const ProbeInspection& insp) {
        return {
            {"package", insp.openocd_package},
            {"found", insp.openocd_available},
            {"exe", insp.openocd ? json(os::to_utf8(insp.openocd->exe)) : json(nullptr)},
            {"scripts",
             (insp.openocd && !insp.openocd->scripts.empty()) ? json(os::to_utf8(insp.openocd->scripts)) : json(nullptr)},
        };
    }

    static json probe_config_json(const ProbeConfig& cfg) {
        return {
            {"package", cfg.package},
            {"interface_desc", cfg.interface_desc},
            {"target_cfg", cfg.target_cfg},
            {"openocd_args", cfg.openocd_args},
            {"sample_mode", std::string(probe_sample_mode_name(cfg.sample_mode))},
            {"target_arch", cfg.target_arch ? json(std::string(arch_name(*cfg.target_arch))) : json(nullptr)},
        };
    }

    json probe_serial_report(const Device& dev, const json& req) {
        const unsigned baud = opt_baud_arg(req);
        const auto r = probe_device(dev, options_.open_source, baud);
        const Family* hinted_family = !dev.family_hint.empty() ? family_by_id(dev.family_hint) : nullptr;
        const Family* probed_family = nullptr;
        if (r.agent) {
            if (hinted_family && hinted_family->handles_arch(r.arch)) {
                probed_family = hinted_family;
            } else {
                probed_family = family_for_arch(r.arch);
            }
        }
        const Family* method_family = probed_family ? probed_family : hinted_family;
        std::string problem; // why the chosen project cannot be built with the agent; none chosen: no problem yet
        if (const auto id = opt_str_arg(req, "project"); id && !id->empty()) {
            try {
                const auto project = project_of(*id);
                require_buildable(project);
                method_family = prepare_project(options_.home, project.dir, project.env, dev.path).family;
            } catch (const std::exception& e) {
                method_family = nullptr;
                problem = e.what();
            }
        }
        const auto targets = probe_targets(method_family);
        const ProbeSampleMode mode =
            method_family ? method_family->probe_sample_mode() : ProbeSampleMode::Auto;
        json result = {{"kind", "serial"},
                       {"busy", r.busy},
                       {"agent", r.agent},
                       {"denied", r.denied},
                       {"family", probed_family ? std::string(probed_family->id()) : ""},
                       {"family_name", probed_family ? std::string(probed_family->name()) : ""},
                       {"probe_targets", probe_targets_json(targets)},
                       {"probe_sample_mode", std::string(probe_sample_mode_name(mode))},
                       {"probe_rate_hint", probe_rate_hint(mode)}};
        if (r.agent) {
            result["arch"] = std::string(arch_name(r.arch));
            result["ncores"] = r.ncores;
            result["cpu_mhz"] = r.cpu_mhz;
            result["caps"] = r.caps;
            result["state"] = r.state;
        }
        result["methods"] =
            methods_json(methods(r, method_family, find_pio(options_.home).has_value(), problem));
        return result;
    }

    json probe_device_report(const Device& dev, const json& req) {
        std::optional<ProjectMeta> proj_meta;
        std::optional<ProjectInfo> proj_info;
        std::string project_problem;
        if (const auto id = opt_str_arg(req, "project"); id && !id->empty()) {
            try {
                proj_meta = project_of(*id);
                if (proj_meta->origin != Origin::None) {
                    if (auto info = read_project(proj_meta->dir, project_problem)) {
                        proj_info = std::move(*info);
                    }
                }
            } catch (const std::exception& e) {
                project_problem = e.what();
            }
        }
        const std::string env = opt_str_arg(req, "env").value_or(proj_meta ? proj_meta->env : std::string{});
        const std::string target_cfg = opt_str_arg(req, "target_cfg").value_or(std::string{});
        const auto insp = inspect_probe(options_.home,
                                        dev,
                                        nullptr,
                                        proj_info ? &*proj_info : nullptr,
                                        env,
                                        target_cfg,
                                        bool(options_.open_probe));
        std::string diag = insp.error;
        if (diag.empty() && !project_problem.empty()) diag = project_problem;
        auto ctx = insp.method_context(false);
        if (!diag.empty()) {
            ctx.available = false;
            ctx.why = diag;
        }
        return {{"kind", "probe"},
                {"busy", false},
                {"agent", false},
                {"denied", false},
                {"family", insp.family ? std::string(insp.family->id()) : ""},
                {"family_name", insp.family ? std::string(insp.family->name()) : ""},
                {"openocd", openocd_status_json(insp)},
                {"probe_config", insp.config.config ? probe_config_json(*insp.config.config) : json(nullptr)},
                {"probe_targets", probe_targets_json(insp.targets)},
                {"probe_sample_mode", std::string(probe_sample_mode_name(insp.sample_mode))},
                {"probe_rate_hint", insp.rate_hint},
                {"error", diag},
                {"methods",
                 methods_json(methods(ProbeResult{}, insp.family, find_pio(options_.home).has_value(), project_problem, ctx))}};
    }

    json probe(const json& req) {
        const auto dev = resolve_any_device(device_arg(req));
        return dev.kind == DeviceKind::Probe ? probe_device_report(dev, req) : probe_serial_report(dev, req);
    }

    json methods_command(const json& req) {
        if (opt_str_arg(req, "device") || opt_str_arg(req, "port")) {
            return probe(req);
        }
        if (const auto vid = opt_str_arg(req, "vid"), pid = opt_str_arg(req, "pid"); vid && pid) {
            Device synth;
            synth.kind = DeviceKind::Probe;
            synth.id = "probe-" + *vid + "-" + *pid;
            synth.name = probe_name(*vid, *pid).value_or("Debug probe");
            synth.title = synth.name;
            synth.family_hint = family_hint_for_usb(*vid, *pid);
            os::UsbInfo usb;
            usb.vid = *vid;
            usb.pid = *pid;
            usb.serial = opt_str_arg(req, "serial").value_or("");
            synth.usb = std::move(usb);
            return probe_device_report(synth, req);
        }
        const auto now = options_.devices ? options_.devices() : list_devices();
        for (const auto& d : now) {
            if (d.kind == DeviceKind::Probe) return probe_device_report(d, req);
        }

        const Family* method_family = nullptr;
        std::string project_problem;
        if (const auto id = opt_str_arg(req, "project"); id && !id->empty()) {
            try {
                const auto project = project_of(*id);
                if (project.origin != Origin::None) {
                    std::string why;
                    if (const auto info = read_project(project.dir, why)) {
                        const std::string env = opt_str_arg(req, "env").value_or(project.env.empty() ? info->default_env : project.env);
                        std::string fam_why;
                        method_family = family_for_project(*info, env, fam_why);
                        if (!method_family) {
                            for (const Family* f : all_families()) {
                                if (f->handles_project(*info, env)) {
                                    method_family = f;
                                    break;
                                }
                            }
                            project_problem = fam_why;
                        }
                    } else {
                        project_problem = why;
                    }
                }
            } catch (const std::exception& e) {
                project_problem = e.what();
            }
        }
        const auto targets = probe_targets(method_family);
        const ProbeSampleMode mode = method_family ? method_family->probe_sample_mode() : ProbeSampleMode::Auto;
        return {
            {"kind", nullptr},
            {"methods", methods_json(methods(ProbeResult{}, method_family, find_pio(options_.home).has_value(), project_problem))},
            {"probe_targets", probe_targets_json(targets)},
            {"probe_sample_mode", std::string(probe_sample_mode_name(mode))},
            {"probe_rate_hint", probe_rate_hint(mode)},
            {"openocd", nullptr},
            {"probe_config", nullptr},
            {"error", "connect a debug probe (JTAG/SWD)"},
        };
    }

    json start_live(std::unique_ptr<ByteSource> source, RunMeta meta, fs::path elf, fs::path project) {
        auto writer = store_.create(std::move(meta));
        json run = writer.meta();
        set_session(Session::live(
            std::move(source), std::move(writer), std::move(elf), std::move(project), emitter(), kLargeRunBytes, options_.home));
        return {{"run", std::move(run)}};
    }

    json probe_run(const json& req) {
        if (busy_) throw std::runtime_error("busy: a build or flash is running");
        if (live()) throw std::runtime_error("a run is live: stop it first");
        const auto dev = resolve_probe(device_arg(req));
        auto settings = settings_arg(req);
        if (settings.env.empty()) {
            if (const auto env_arg = opt_str_arg(req, "env"); env_arg && !env_arg->empty()) settings.env = *env_arg;
        }
        if (settings.target_cfg.empty()) {
            if (const auto t_arg = opt_str_arg(req, "target_cfg"); t_arg && !t_arg->empty()) settings.target_cfg = *t_arg;
        }
        if (settings.elf.empty()) {
            if (const auto e_arg = opt_str_arg(req, "elf"); e_arg && !e_arg->empty()) settings.elf = os::from_utf8(*e_arg);
        }

        std::string project_id;
        fs::path project_dir, project_elf;
        std::optional<ProjectInfo> project_info;
        std::string project_env;
        if (const auto id = opt_str_arg(req, "project"); id && !id->empty()) {
            const auto project = project_of(*id);
            project_id = project.id;
            project_dir = project.dir;
            project_elf = project.elf;
            project_env = project.env;
            if (project.origin != Origin::None) {
                std::string why;
                project_info = read_project(project.dir, why);
                if (!project_info) throw std::runtime_error(why);
            }
        }

        RunSettings plan_settings = settings;
        if (plan_settings.env.empty() && !project_env.empty()) plan_settings.env = project_env;

        const auto plan = make_probe_plan(ProbePlanRequest{
            .home = options_.home,
            .probe = dev,
            .project = project_info,
            .project_elf = project_elf,
            .settings = plan_settings,
            .assume_openocd_available = bool(options_.open_probe),
        });

        OpenOcdSourceOptions ocd_opts;
        ocd_opts.sample_mode = plan.config.sample_mode;
        ocd_opts.arch = plan.config.target_arch;
        ocd_opts.elf = plan.elf;
        if (req.contains("poll_hz") && !req["poll_hz"].is_null()) {
            if (!req["poll_hz"].is_number_integer()) throw std::runtime_error("invalid argument: poll_hz");
            const auto v = req["poll_hz"].get<long long>();
            if (v < 0 || v > 65535) throw std::runtime_error("invalid argument: poll_hz out of range");
            ocd_opts.poll_hz = static_cast<std::uint16_t>(v);
        }
        ocd_opts.label = plan.config.target_cfg.empty()
                             ? plan.config.interface_desc
                             : std::format("{} ({})", plan.config.interface_desc, plan.config.target_cfg);

        std::unique_ptr<ByteSource> source;
        if (options_.open_probe) {
            source = options_.open_probe(plan.config, ocd_opts);
            if (!source) throw std::runtime_error("probe source factory returned null");
        } else {
            source = OpenOcdSource::start_with_config(*plan.openocd, plan.config, ocd_opts);
        }

        remember_settings(project_id, settings);
        return start_live(std::move(source),
                          {.name = str_arg(req, "name"),
                           .project = os::to_utf8(project_dir),
                           .env = plan.env,
                           .port = dev.name.empty() ? dev.title : dev.name,
                           .device_id = dev.id,
                           .project_id = project_id,
                           .settings = settings},
                          plan.elf,
                          std::move(project_dir));
    }

    json attach(const json& req) {
        if (busy_) throw std::runtime_error("busy: a build or flash is running");
        if (live()) throw std::runtime_error("a run is live: stop it first");
        const auto dev = resolve_serial(device_arg(req));
        std::string project_id;
        const auto settings = settings_arg(req);
        const unsigned baud = settings.telemetry_baud != 0 ? settings.telemetry_baud : opt_baud_arg(req);
        if (baud != 0 && !is_supported_baud(baud)) {
            throw std::runtime_error(std::format("unsupported baud rate: {}", baud));
        }
        std::string missing_project_elf;
        fs::path project_dir, elf = !settings.elf.empty() ? settings.elf : os::from_utf8(opt_str_arg(req, "elf").value_or(""));
        if (!elf.empty() && !fs::exists(elf)) throw std::runtime_error("the firmware ELF does not exist: " + os::to_utf8(elf));
        if (const auto id = opt_str_arg(req, "project"); id && !id->empty()) {
            const auto project = project_of(*id);
            project_id = project.id;
            project_dir = project.dir;
            if (elf.empty() && !project.elf.empty()) { // a project without code may still have been given its ELF
                if (fs::exists(project.elf)) {
                    elf = project.elf;
                } else {
                    missing_project_elf = os::to_utf8(project.elf);
                }
            }
        }
        auto source = open_device_source(dev, options_.open_source, baud);
        if (!missing_project_elf.empty()) {
            send({{"event", "notice"}, {"text", "project firmware ELF does not exist: " + missing_project_elf}});
        }
        remember_settings(project_id, settings);
        return start_live(std::move(source),
                          {.name = str_arg(req, "name"),
                           .project = os::to_utf8(project_dir),
                           .port = dev.name.empty() ? dev.path : dev.name,
                           .device_id = dev.id,
                           .project_id = project_id,
                           .settings = settings},
                          std::move(elf), std::move(project_dir));
    }

    // ---- projects -----------------------------------------------------------------------------------------------------
    ProjectMeta project_of(const std::string& id) {
        auto project = projects_.get(id);
        if (!project) throw std::runtime_error("no such project: " + id);
        return std::move(*project);
    }

    // Building runs the project's own scripts (platformio.ini extra_scripts): a project from the internet needs the user's yes first.
    static void require_buildable(const ProjectMeta& project) {
        if (project.origin == Origin::None)
            throw std::runtime_error("this project has no source code: add a folder or a GitHub link to build with the agent");
        if (!project.trusted)
            throw std::runtime_error("this project came from GitHub and has not been trusted yet: open it and press Trust before building");
    }

    // The record plus what the folder says now: its environments, and why it cannot be used (moved, deleted).
    json project_json(const ProjectMeta& project) {
        json j = project;
        j["envs"] = json::array();
        j["problem"] = "";
        if (project.origin != Origin::None) {
            std::string why;
            if (const auto info = read_project(project.dir, why)) j["envs"] = info->envs;
            else j["problem"] = why;
        }
        return j;
    }

    json list_projects() {
        std::map<std::string, std::pair<unsigned, std::string>> runs; // project id -> run count, start of the newest run
        for (const auto& run : store_.list()) { // newest first
            auto& entry = runs[run.project_id];
            if (entry.first++ == 0) entry.second = run.started;
        }
        auto list = json::array();
        for (const auto& project : projects_.list()) {
            json j = project_json(project);
            const auto it = runs.find(project.id);
            j["run_count"] = it == runs.end() ? 0u : it->second.first;
            j["last_run"] = it == runs.end() ? json(nullptr) : json(it->second.second);
            list.push_back(std::move(j));
        }
        return list;
    }

    json update_project(const json& req) {
        const auto id = str_arg(req, "project");
        const auto current = project_of(id);
        ProjectUpdate change;
        change.name = opt_str_arg(req, "name");
        change.env = opt_str_arg(req, "env");
        if (req.contains("trusted") && req["trusted"].is_boolean()) change.trusted = req["trusted"].get<bool>();
        if (change.env && !change.env->empty()) {
            std::string why;
            const auto info = current.origin == Origin::None ? std::nullopt : read_project(current.dir, why);
            if (!info || std::ranges::find(info->envs, *change.env) == info->envs.end())
                throw std::runtime_error(std::format("platformio.ini has no environment '{}'", *change.env));
        }
        return project_json(*projects_.update(id, change));
    }

    // folder: a PlatformIO project (or a repository with one under firmware/*) the user chose; git: a clone of a GitHub repository;
    // none: just a board, optionally with the firmware's ELF.
    json add_project(const json& req) {
        const auto source = str_arg(req, "source");
        auto name = opt_str_arg(req, "name").value_or("");
        if (source == "folder") {
            const fs::path chosen = os::from_utf8(str_arg(req, "dir"));
            std::string why;
            const auto found = find_project(chosen, why);
            if (!found) throw std::runtime_error(why);
            const auto info = read_project(*found, why);
            if (!info) throw std::runtime_error(why);
            if (name.empty()) {
                std::error_code abs_ec;
                name = fs::absolute(chosen, abs_ec).lexically_normal().parent_path().empty() ? "project" : os::to_utf8(info->dir.filename());
            }
            // the user picked their own folder, so it is trusted; they are not asked again
            return project_json(projects_.create({.name = name, .origin = Origin::Folder, .dir = info->dir, .env = info->default_env, .trusted = true}));
        }
        if (source == "git") {
            const auto repo = parse_github_url(str_arg(req, "url"));
            if (!repo) throw std::runtime_error("paste the link of a repository, like https://github.com/owner/repo");
            auto project = projects_.create({.name = name.empty() ? repo->name : name, .origin = Origin::Git, .url = repo->url});
            try {
                const auto dir = clone_project(*repo, projects_.clone_dir(project.id), build_line());
                std::string why;
                const auto info = read_project(dir, why);
                if (!info) throw std::runtime_error(why);
                project = *projects_.update(project.id, {.env = info->default_env, .dir = info->dir});
            } catch (...) {
                projects_.remove(project.id); // no half-made project is left behind
                throw;
            }
            return project_json(project); // not trusted yet
        }
        if (source == "none") {
            const auto elf = os::from_utf8(opt_str_arg(req, "elf").value_or(""));
            if (!elf.empty() && !elf_machine(elf)) throw std::runtime_error("that file is not an ELF (a firmware .elf)");
            if (name.empty()) name = elf.empty() ? "Board" : os::to_utf8(elf.stem());
            return project_json(projects_.create({.name = name, .origin = Origin::None}, elf));
        }
        throw std::runtime_error("source must be \"folder\", \"git\" or \"none\"");
    }

    // What the machine has for the jobs the app needs done: PlatformIO to build, git for GitHub links, and port access helpers.
    json setup_info() {
        auto path_or_null = [](const std::optional<fs::path>& p) { return p ? json(os::to_utf8(*p)) : json(nullptr); };
        const auto py = os::find_python();
        return {{"pio", path_or_null(find_pio(options_.home))},
                {"python", py && !py->empty() ? json((*py)[0]) : json(nullptr)},
                {"python_hint", os::python_hint()},
                {"git", path_or_null(os::find_in_path("git"))},
                {"can_grant_access", os::can_grant_access()},
                {"os", std::string(os::kind_name())},
                {"user", os::current_user()}};
    }

    json install_pio_command() {
        if (find_pio(options_.home)) throw std::runtime_error("PlatformIO is already installed");
        const auto python = os::find_python();
        if (!python) throw std::runtime_error("Python 3 was not found: " + os::python_hint() + ", then try again");
        install_pio(*python, options_.home, build_line());
        return {{"pio", os::to_utf8(*find_pio(options_.home))}};
    }

    // Gives this user access to a serial port that belongs to a group they are not in.
    json grant_access(const json& req) {
        const auto dev = resolve_serial(device_arg(req));
        const auto before = os::port_access(dev.path);
        if (before.ok) return {{"ok_now", true}, {"relogin", false}}; // nothing to do
        const auto user = os::current_user();
        const auto command = os::grant_access_command(dev.path, user, before.group);
        if (!command) {
            if (!os::can_grant_access())
                throw std::runtime_error(os::grant_access_unavailable(dev.path, user, before.group));
            throw std::runtime_error("cannot build the command for this user or port");
        }
        const int code = os::run_lines(command->argv, command->env, build_line());
        if (code == 126 || code == 127) throw std::runtime_error("the password prompt was cancelled, or the password was wrong");
        if (code != 0) throw std::runtime_error(std::format("granting access failed (exit code {})", code));
        const auto after = os::port_access(dev.path);
        return {{"ok_now", after.ok}, {"relogin", !after.in_group}}; // relogin: the group applies from the next login, the ACL until the board is replugged
    }

    json devices_command() const {
        const auto now = options_.devices ? options_.devices() : list_devices();
        auto list = json::array();
        for (const auto& d : now) {
            json usb = nullptr;
            if (d.usb) {
                usb = {{"vid", d.usb->vid},
                       {"pid", d.usb->pid},
                       {"serial", d.usb->serial},
                       {"location", d.usb->location},
                       {"product", d.usb->product},
                       {"manufacturer", d.usb->manufacturer}};
            }
            const Family* hinted = d.family_hint.empty() ? nullptr : family_by_id(d.family_hint);
            list.push_back({{"id", d.id},
                            {"kind", d.kind == DeviceKind::Probe ? "probe" : "serial"},
                            {"path", d.path},
                            {"name", d.name},
                            {"title", d.title},
                            {"usb", std::move(usb)},
                            {"access",
                             {{"ok", d.access.ok},
                              {"group", d.access.group},
                              {"in_group", d.access.in_group},
                              {"fixable", d.access.fixable}}},
                            {"family_hint", d.family_hint},
                            {"family_hint_name", hinted ? std::string(hinted->name()) : ""}});
        }
        return {{"devices", std::move(list)}, {"can_grant_access", os::can_grant_access()}};
    }

    // ---- slow commands, one at a time, on a worker thread ------------------------------------------------------------
    void run_long(const json& id, const std::string& cmd, const json& req) {
        if (busy_.exchange(true)) throw std::runtime_error("busy: another build or flash is running");
        if (worker_.joinable()) worker_.join(); // the previous one has finished (it cleared busy_)
        worker_ = std::thread([this, id, cmd, req] {
            try {
                reply(id, cmd == "new_run" ? new_run(req) : cmd == "remove_agent" ? remove_agent(req) : cmd == "project_add" ? add_project(req)
                                : cmd == "install_pio" ? install_pio_command() : cmd == "grant_access" ? grant_access(req) : chip_id_command(req));
            } catch (const std::exception& e) {
                fail(id, e.what());
            }
            busy_ = false;
        });
    }

    struct PreparedDevice {
        Prepared prepared;
        Device device;
    };

    // The project the request names, checked and ready to build (trusted, with source).
    PreparedDevice prepare(const json& req) {
        const auto project = project_of(str_arg(req, "project"));
        require_buildable(project);
        auto dev = resolve_serial(device_arg(req));
        auto p = prepare_project(options_.home, project.dir, opt_str_arg(req, "env").value_or(project.env), dev.path);
        return {std::move(p), std::move(dev)};
    }
    LineFn build_line() {
        return [this](std::string_view line) { send({{"event", "build"}, {"line", std::string(line)}}); };
    }

    json new_run(const json& req) {
        const auto pd = prepare(req);
        const auto& p = pd.prepared;
        const auto& dev = pd.device;
        if (live()) throw std::runtime_error("stop the live run first");
        const auto settings = settings_arg(req);
        // Resolve any separate telemetry port before flashing so a missing/invalid port fails immediately.
        const Device telemetry_dev =
            settings.telemetry_device.empty() ? dev : resolve_serial(settings.telemetry_device);
        // every setting is checked before the board is touched; a typo in a field costs nothing
        const auto plan = make_plan(p, options_.agent_dir, settings);
        write_plan_files(p, options_.agent_dir, plan);
        flash_agent(p, options_.home, options_.backup_dir, plan.build, plan.upload, build_line());
        const unsigned baud = p.family->effective_baud(settings);
        auto source = open_after_upload(telemetry_dev.id, options_.devices ? options_.devices : list_devices,
                                        options_.open_source, baud);
        remember_settings(str_arg(req, "project"), settings);
        const bool separate_telemetry = telemetry_dev.id != dev.id;
        return start_live(
            std::move(source),
            {.name = str_arg(req, "name"),
             .project = os::to_utf8(p.project.dir),
             .env = plan.env,
             .port = dev.name.empty() ? dev.path : dev.name,
             .device_id = dev.id,
             .telemetry_port = separate_telemetry ? (telemetry_dev.name.empty() ? telemetry_dev.path : telemetry_dev.name) : "",
             .telemetry_device_id = separate_telemetry ? telemetry_dev.id : "",
             .project_id = str_arg(req, "project"),
             .settings = settings},
            settings.elf.empty() ? plan.elf : settings.elf, p.project.dir);
    }

    // ---- run settings -------------------------------------------------------------------------------------------------
    static RunSettings settings_arg(const json& req) {
        return req.contains("settings") && req["settings"].is_object() ? req["settings"].get<RunSettings>() : RunSettings{};
    }

    // What a run used is offered again before the next one (the panel is shown every time, pre-filled with it). The two typed
    // command lines, host-side telemetry device, and ELF are not: they belong to that board and that build. Target telemetry
    // settings (transport, baud, pins) stay. The run itself keeps all of its settings.
    void remember_settings(const std::string& project_id, RunSettings settings) {
        settings.build_command.clear();
        settings.upload_command.clear();
        settings.elf.clear();
        settings.telemetry_device.clear();
        if (!project_id.empty()) projects_.update(project_id, {.last_settings = std::move(settings)});
    }

    // What the settings panel needs: the detected values, what the project used last, and the exact commands for the settings
    // the panel holds right now (so the preview and the real run come from the same make_plan). A field that does not hold up is
    // reported as `error` next to the commands, not as a failed request: the panel is being edited.
    json run_plan(const json& req) {
        const auto project = project_of(str_arg(req, "project"));
        const auto mode = opt_str_arg(req, "mode").value_or("new_run");
        json result = {{"last", project.last_settings ? json(*project.last_settings) : json(nullptr)}, {"commands", nullptr}, {"error", ""}};
        RunSettings detected;
        detected.elf = project.elf; // a project without code may have been given its ELF
        if (mode == "attach") {
            const auto settings = settings_arg(req);
            result["detected"] = detected;
            result["caps"] = {{"memcheck", false}};
            result["supported_bauds"] = supported_bauds_json();
            if (settings.telemetry_baud != 0 && !is_supported_baud(settings.telemetry_baud)) {
                result["error"] = std::format("unsupported baud rate: {}", settings.telemetry_baud);
            }
            return result;
        }
        if (mode == "no_flash") {
            const auto dev = resolve_probe(device_arg(req));
            const auto settings = settings_arg(req);
            std::optional<ProjectInfo> project_info;
            std::string project_err;
            if (project.origin != Origin::None) {
                project_info = read_project(project.dir, project_err);
            }
            if (project_info) {
                detected.env = project.env.empty() ? project_info->default_env : project.env;
                if (const Family* fam = resolve_probe_family(dev, &*project_info, detected.env)) {
                    detected.target_cfg = fam->openocd_target_cfg(*project_info, detected.env);
                }
            }
            const std::string effective_env = !settings.env.empty() ? settings.env : detected.env;
            const auto insp = inspect_probe(options_.home,
                                            dev,
                                            nullptr,
                                            project_info ? &*project_info : nullptr,
                                            effective_env,
                                            settings.target_cfg,
                                            bool(options_.open_probe));
            std::string elf_hint;
            if (!project.elf.empty()) {
                elf_hint = os::to_utf8(project.elf);
            } else if (project_info) {
                const auto arch = insp.config.config
                                      ? insp.config.config->target_arch
                                      : (insp.family ? insp.family->probe_target_arch(settings.target_cfg) : std::nullopt);
                if (const auto found = find_probe_elf(*project_info, effective_env, arch); !found.empty()) {
                    elf_hint = os::to_utf8(found);
                }
            }

            result["detected"] = detected;
            result["caps"] = {{"memcheck", false}};
            result["envs"] = project_info ? json(project_info->envs) : json::array();
            result["elf_hint"] = elf_hint;
            result["probe_targets"] = probe_targets_json(insp.targets);
            result["probe_sample_mode"] = std::string(probe_sample_mode_name(insp.sample_mode));
            result["probe_rate_hint"] = insp.rate_hint;
            result["openocd"] = openocd_status_json(insp);
            result["probe_config"] = insp.config.config ? probe_config_json(*insp.config.config) : json(nullptr);
            result["note"] = "No firmware will be modified or flashed. Profiles flat PCs via debug probe.";
            result["summary"] = "";
            result["warning"] = "";
            if (!project_err.empty()) {
                result["error"] = project_err;
                return result;
            }
            try {
                RunSettings plan_settings = settings;
                if (plan_settings.env.empty() && !detected.env.empty()) plan_settings.env = detected.env;
                const auto plan = make_probe_plan(ProbePlanRequest{
                    .home = options_.home,
                    .probe = dev,
                    .project = project_info,
                    .project_elf = project.elf,
                    .settings = plan_settings,
                    .assume_openocd_available = bool(options_.open_probe),
                });
                result["commands"] = {{"openocd", plan.command_text},
                                      {"package", plan.config.package},
                                      {"interface", plan.config.interface_desc},
                                      {"target_cfg", plan.config.target_cfg},
                                      {"env", json::array()}};
                result["summary"] = plan.summary;
                result["note"] = plan.note;
                if (!plan.elf.empty()) result["elf_hint"] = os::to_utf8(plan.elf);
            } catch (const std::exception& e) {
                result["error"] = e.what();
            }
            return result;
        }
        if (mode != "new_run") throw std::runtime_error("unknown mode: " + mode);
        require_buildable(project);
        const auto dev = resolve_serial(device_arg(req));
        const auto p = prepare_project(options_.home, project.dir, project.env, dev.path);
        detected.env = p.env;
        detected.rate_hz = kDefaultRateHz;
        detected.elf.clear(); // a new run finds its ELF after the build: nothing to offer here
        detected.telemetry_transport = p.family ? p.family->default_telemetry_transport() : "";
        detected.telemetry_baud = p.family ? p.family->agent_baud() : 0;
        result["detected"] = detected;
        result["caps"] = {{"memcheck", p.family ? p.family->caps().memcheck : false}};
        result["envs"] = p.project.envs;
        result["supported_bauds"] = supported_bauds_json();
        result["telemetry_options"] = p.family ? telemetry_options_json(p.family->telemetry_options()) : json::array();
        const auto detected_plan = make_plan(p, options_.agent_dir, {});
        result["elf_hint"] = os::to_utf8(detected_plan.elf); // where the build puts it; used when no ELF is chosen
        result["detected_commands"] = {{"build", detected_plan.build_text}, {"upload", detected_plan.upload_text}};
        result["warning"] = "";
        try {
            const auto settings = settings_arg(req);
            if (!settings.telemetry_device.empty()) (void)resolve_serial(settings.telemetry_device);
            const auto plan = make_plan(p, options_.agent_dir, settings);
            result["commands"] = {{"build", plan.build_text}, {"upload", plan.upload_text}, {"env", plan.build.env}};
            std::string warn = plan.warning;
            // a typed upload line replaces the one that names the chosen board: say so when it names no board at all
            if (!settings.upload_command.empty() && plan.upload_text.find(p.port) == std::string::npos) {
                const std::string upload_warn =
                    "the upload command does not mention " + p.port + ", the board you chose: make sure it flashes that one";
                warn = warn.empty() ? upload_warn : (warn + " " + upload_warn);
            }
            result["warning"] = warn;
        } catch (const std::exception& e) {
            result["error"] = e.what();
        }
        return result;
    }

    json remove_agent(const json& req) {
        const auto how = opt_str_arg(req, "how").value_or("restore");
        if (how != "restore" && how != "rebuild") throw std::runtime_error("how must be \"restore\" or \"rebuild\"");
        if (how == "rebuild") {
            const auto pd = prepare(req);
            set_session(nullptr); // the port must be free for the upload
            run_pio(plain_flash(pd.prepared.pio, pd.prepared.project, pd.prepared.env, pd.prepared.port), build_line());
            return json::object();
        }
        const auto pio = find_pio(options_.home);
        if (!pio) throw std::runtime_error(kNoPio);
        const auto dev = resolve_serial(device_arg(req));
        set_session(nullptr);
        restore_flash(*pio, options_.home, dev.path, options_.backup_dir, build_line(), dev.family_hint);
        return json::object();
    }

    json chip_id_command(const json& req) {
        if (live()) throw std::runtime_error("stop the live run first");
        const auto pio = find_pio(options_.home);
        if (!pio) throw std::runtime_error(kNoPio);
        const auto dev = resolve_serial(device_arg(req));
        const auto id = identify_board({options_.home, *pio, options_.agent_dir}, dev.path, {}, dev.family_hint);
        if (id.chip.empty()) throw std::runtime_error("could not identify the board on " + dev.path);
        return {{"chip", id.chip}};
    }

    std::ostream& out_;
    std::mutex out_mutex_;
    ServeOptions options_;
    RunStore store_;
    ProjectStore projects_;
    std::mutex session_mutex_;
    std::shared_ptr<Session> session_;
    std::atomic<bool> busy_{false};
    std::thread worker_; // last: joined before the rest goes away
};

} // namespace

int serve(std::istream& in, std::ostream& out, const ServeOptions& options) { return Server(out, options).run(in); }

} // namespace malgrind::host
