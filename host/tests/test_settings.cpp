// Run settings self-check: the command-line splitter, and how settings turn into the commands of a run.
#include "env.hpp"
#include "families/family.hpp"
#include "os/paths.hpp"
#include "os/tools.hpp"
#include "pipe_stream.hpp"
#include "plan.hpp"
#include "serve.hpp"
#include "settings.hpp"
#include "stream.hpp"

#ifndef _WIN32
#include "pty.hpp"
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>

using namespace malgrind::host;
namespace fs = std::filesystem;

namespace {

using Words = std::vector<std::string>;

bool contains(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }
bool has_env(const Invocation& inv, const std::string& entry) { return std::ranges::find(inv.env, entry) != inv.env.end(); }
bool has_env_starting(const Invocation& inv, std::string_view prefix) {
    return std::ranges::any_of(inv.env, [&](const std::string& e) { return e.starts_with(prefix); });
}

void split_and_join_agree() {
    for (const Words& words : {Words{"pio", "run"}, Words{"a b", "c"}, Words{"it's"}, Words{"say \"hi\""}, Words{"", "x"}, Words{"back\\slash"},
                               Words{"$(id)", "`x`", "a;b"}, Words{"\xc3\xbcn\xc3\xaf"}, Words{"line\nbreak"}, Words{"-DX=\"a b\""}}) {
        const auto text = join_command(words);
        assert(split_command(text) == words && !text.empty());
    }
    assert((split_command(R"(a "b c" 'd e' f\ g "" "q\"r")") == Words{"a", "b c", "d e", "f g", "", "q\"r"}));
    assert((split_command("  one   two  ") == Words{"one", "two"}) && split_command("")->empty() && split_command("   ")->empty());
    assert(!split_command("a \"b") && !split_command("a 'b") && !split_command("trailing\\"));
    assert(join_command({"pio", "run", "-d", "/p", "-e", "esp32dev"}) == "pio run -d /p -e esp32dev"); // nothing to quote, nothing added
}

// A project with two environments, and the repository as the place the agent files live.
struct World {
    fs::path root = fs::canonical(fs::temp_directory_path()) / "malgrind_settings";
    fs::path project = root / "my proj"; // a space: it must be quoted in the text, and stay one argument
    World() {
        fs::remove_all(root);
        fs::create_directories(project);
        std::ofstream(project / "platformio.ini") << "[env:a]\n[env:b]\n";
    }
    ~World() { fs::remove_all(root); }
    [[nodiscard]] Prepared prepared() const {
        return {"/opt/pio", ProjectInfo{project, {"a", "b"}, "a"}, "a", "/dev/ttyUSB0", family_by_id("esp32")};
    }
};
const fs::path kAgent = MALGRIND_SOURCE_DIR;

void defaults_are_the_detected_commands() {
    World w;
    const auto p = w.prepared();
    const auto plan = make_plan(p, kAgent, {});
    const auto cmds = p.family->agent_commands(ToolContext{{}, p.pio, kAgent}, p.project, "a", p.port, {}, false);
    assert(plan.build.argv == cmds.build.argv && plan.build.env == cmds.build.env &&
           plan.upload.argv == cmds.upload.argv && plan.upload.env == cmds.upload.env && plan.elf == cmds.elf);
    assert(!has_env_starting(plan.build, "MALGRIND_RATE_HZ") && !has_env_starting(plan.build, "PLATFORMIO_BUILD_FLAGS")); // nothing is added
    assert(contains(plan.build_text, "pio run -d '" + w.project.string() + "' -e a") && !contains(plan.build_text, "upload"));
    assert(contains(plan.upload_text, "-t upload --upload-port /dev/ttyUSB0"));
}

void settings_change_both_commands() {
    World w;
    RunSettings s;
    s.env = "b";
    s.extra_args = "--verbose 'a b'";
    s.rate_hz = 500;
    s.build_flags = "-DFOO=1 -DBAR";
    const auto plan = make_plan(w.prepared(), kAgent, s);
    for (const auto* inv : {&plan.build, &plan.upload}) {
        assert(inv->argv.size() > 3 && *(inv->argv.end() - 2) == "--verbose" && inv->argv.back() == "a b"); // appended, one word each
        assert(std::ranges::find(inv->argv, "b") != inv->argv.end() && std::ranges::find(inv->argv, "a") == inv->argv.end()); // -e b
        assert(has_env(*inv, "PLATFORMIO_BUILD_FLAGS=-DFOO=1 -DBAR") && !has_env_starting(*inv, "MALGRIND_RATE_HZ")); // the rate is not an env var
        assert(has_env_starting(*inv, "PLATFORMIO_EXTRA_SCRIPTS=") && has_env_starting(*inv, "MALGRIND_SDKCONFIG=")); // the agent injection stays
        assert(contains(inv->env.back(), "=") && contains(plan.build_text, "'a b'"));
    }
    assert(contains(plan.upload_text, "-t upload") && plan.rate_hz == 500 && plan.env == "b");
}

std::string slurp(const fs::path& file) {
    std::ifstream in(file);
    return {std::istreambuf_iterator<char>(in), {}};
}

// The rate reaches the agent as an sdkconfig key (a changed sdkconfig makes IDF rebuild the agent; a changed environment variable
// would not), and only when the user set one.
void the_rate_is_written_into_the_sdkconfig() {
    World w;
    std::ofstream(w.project / "sdkconfig.a") << "CONFIG_USER=1\n";
    auto p = w.prepared();
    write_plan_files(p, kAgent, make_plan(p, kAgent, {}));
    const auto sdkconfig = w.project / ".pio/malgrind/sdkconfig.a";
    assert(contains(slurp(sdkconfig), "CONFIG_USER=1") && !contains(slurp(sdkconfig), "CONFIG_MALGRIND_RATE_HZ")); // default: the Kconfig's 997
    write_plan_files(p, kAgent, make_plan(p, kAgent, {.rate_hz = 500}));
    assert(contains(slurp(sdkconfig), "CONFIG_MALGRIND_RATE_HZ=500\n") && contains(slurp(sdkconfig), "CONFIG_USER=1")); // and the user's keys stay
    assert(contains(slurp(sdkconfig), "CONFIG_ESP_CONSOLE_UART_BAUDRATE=921600")); // as do the agent's own
    write_plan_files(p, kAgent, make_plan(p, kAgent, {.rate_hz = 800}));
    assert(contains(slurp(sdkconfig), "CONFIG_MALGRIND_RATE_HZ=800") && !contains(slurp(sdkconfig), "RATE_HZ=500")); // a change replaces the line
    write_plan_files(p, kAgent, make_plan(p, kAgent, {}));
    assert(!contains(slurp(sdkconfig), "CONFIG_MALGRIND_RATE_HZ")); // and back to the default
    assert(contains(slurp(sdkconfig), "# CONFIG_MALGRIND_MEMCHECK is not set"));
    assert(!contains(slurp(sdkconfig), "CONFIG_HEAP_USE_HOOKS"));

    const auto mem_plan = make_plan(p, kAgent, {.check_memory = true});
    assert(mem_plan.check_memory);
    write_plan_files(p, kAgent, mem_plan);
    assert(contains(slurp(sdkconfig), "CONFIG_MALGRIND_MEMCHECK=y\n"));
    assert(contains(slurp(sdkconfig), "CONFIG_HEAP_USE_HOOKS=y\n"));
    assert(contains(slurp(sdkconfig), "CONFIG_HEAP_POISONING_COMPREHENSIVE=y\n"));
    assert(contains(slurp(sdkconfig), "CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY=y\n"));

    write_plan_files(p, kAgent, make_plan(p, kAgent, {.check_memory = false}));
    assert(contains(slurp(sdkconfig), "# CONFIG_MALGRIND_MEMCHECK is not set\n"));
    assert(!contains(slurp(sdkconfig), "CONFIG_MALGRIND_MEMCHECK=y"));
    assert(!contains(slurp(sdkconfig), "CONFIG_HEAP_USE_HOOKS"));
    // the Kconfig option exists in the agent, with the default the app shows
    assert(contains(slurp(fs::path(MALGRIND_SOURCE_DIR) / "agent/esp32/malgrind/Kconfig.projbuild"), "default 997") && kDefaultRateHz == 997);
    assert(contains(slurp(fs::path(MALGRIND_SOURCE_DIR) / "agent/esp32/malgrind/Kconfig.projbuild"), "config MALGRIND_MEMCHECK"));
}

// PlatformIO configures CMake once and then keeps it: a build directory made with other agent files would silently ignore a
// Kconfig option that a newer malgrind added. So the directory is deleted when the agent's files differ from the ones it was made with.
void a_build_made_with_other_agent_files_is_started_clean() {
    World w;
    const auto agent = w.root / "agent-copy";
    fs::create_directories(agent / "agent");
    fs::copy(fs::path(MALGRIND_SOURCE_DIR) / "agent/esp32", agent / "agent/esp32", fs::copy_options::recursive);
    const auto p = w.prepared();
    const auto marker = w.project / ".pio/malgrind/build/esp32dev/old-configuration";
    fs::create_directories(marker.parent_path());
    std::ofstream(marker) << "x";

    write_plan_files(p, agent, make_plan(p, agent, {}));
    assert(!fs::exists(marker)); // made before the stamp existed (a malgrind 0.3 build): configured without today's Kconfig
    fs::create_directories(marker.parent_path()); // the clean start removed the directory; a new build makes it again
    std::ofstream(marker) << "x";
    write_plan_files(p, agent, make_plan(p, agent, {.rate_hz = 600}));
    assert(fs::exists(marker)); // the same agent files, only the rate changed: the build is kept (the sdkconfig change is enough)
    std::ofstream(agent / "agent/esp32/malgrind/Kconfig.projbuild", std::ios::app) << "\n# changed\n";
    write_plan_files(p, agent, make_plan(p, agent, {.rate_hz = 600}));
    assert(!fs::exists(marker)); // other agent files than the build was made with

    fs::create_directories(marker.parent_path());
    std::ofstream(marker) << "x";
    std::ofstream(agent / "agent/esp32/sdkconfig.memcheck", std::ios::app) << "\n# changed\n";
    write_plan_files(p, agent, make_plan(p, agent, {.rate_hz = 600}));
    assert(!fs::exists(marker)); // sdkconfig.memcheck is covered by agent.stamp too
}

void an_override_replaces_the_line_but_not_the_agent() {
    World w;
    RunSettings s;
    s.extra_args = "--ignored";
    const std::string helper = os::to_utf8(fs::path(MALGRIND_HELPER_ECHO).lexically_normal());
    const std::string cmd_text = join_command({helper, "build", "with space"});
    s.build_command = cmd_text;
    const auto plan = make_plan(w.prepared(), kAgent, s);
    assert((plan.build.argv == Words{helper, "build", "with space"})); // exactly what was typed; the extra arguments are not added to it
    assert(has_env_starting(plan.build, "PLATFORMIO_EXTRA_SCRIPTS=") && has_env_starting(plan.build, "MALGRIND_SDKCONFIG="));
    assert(plan.build_text == cmd_text);
    assert(std::ranges::find(plan.upload.argv, "--ignored") != plan.upload.argv.end()); // the upload line is still the detected one

    struct ScopedPath {
        std::optional<std::string> prev = os::get_env("PATH");
        explicit ScopedPath(const fs::path& dir) { os::set_env("PATH", os::to_utf8(dir)); }
        ~ScopedPath() {
            if (prev) os::set_env("PATH", *prev);
            else os::unset_env("PATH");
        }
    } path_guard(fs::path(MALGRIND_HELPER_ECHO).parent_path());
    s.build_command = "helper_echo --sleep-ms 0"; // a program found on PATH is accepted too
    assert((make_plan(w.prepared(), kAgent, s).build.argv == Words{"helper_echo", "--sleep-ms", "0"}));
}

void bad_settings_name_the_field() {
    World w;
    const auto message = [&](RunSettings s) -> std::string {
        try {
            (void)make_plan(w.prepared(), kAgent, s);
        } catch (const std::exception& e) {
            return e.what();
        }
        return "";
    };
    assert(contains(message({.env = "zzz"}), "no environment 'zzz'"));
    assert(contains(message({.rate_hz = 9}), "between 10 and 5000") && contains(message({.rate_hz = 5001}), "between 10 and 5000"));
    assert(message({.rate_hz = 10}).empty() && message({.rate_hz = 5000}).empty());
    assert(contains(message({.elf = w.root / "missing.elf"}), "ELF does not exist"));
    assert(contains(message({.extra_args = "a \"b"}), "extra arguments"));
    assert(contains(message({.build_command = "no-such-program-xyz run"}), "build command") && contains(message({.build_command = "no-such-program-xyz run"}), "not found"));
    assert(contains(message({.upload_command = "/no/such/tool"}), "upload command"));
    assert(contains(message({.build_command = "echo \"open"}), "not a command line"));
    assert(contains(message({.target_cfg = "-c shutdown"}), "invalid target config"));
    assert(contains(message({.target_cfg = std::string("target/a.cfg\x1a")}), "control characters"));
}

void a_plan_writes_nothing() {
    World w;
    (void)make_plan(w.prepared(), kAgent, {.extra_args = "-v", .rate_hz = 600});
    assert(!fs::exists(w.project / ".pio") && std::distance(fs::directory_iterator(w.project), {}) == 1); // only platformio.ini
}

void settings_survive_json() {
    RunSettings s{.env = "b", .extra_args = "-v", .build_flags = "-DX", .rate_hz = 800, .check_memory = true, .elf = "/x/y.elf", .build_command = "pio run", .upload_command = "", .target_cfg = "target/esp32s3.cfg"};
    const nlohmann::json j = s;
    assert(j["rate_hz"] == 800 && j["check_memory"] == true && j["elf"] == "/x/y.elf" &&
           j["target_cfg"] == "target/esp32s3.cfg" && j.get<RunSettings>() == s);
    assert(RunSettings{}.check_memory == false);
    assert(RunSettings{}.target_cfg.empty());
    assert(nlohmann::json::parse(R"({"rate_hz": 500})").get<RunSettings>() == RunSettings{.rate_hz = 500}); // missing keys: defaults
    assert(nlohmann::json::parse(R"({"rate_hz": "fast", "env": 3, "check_memory": "yes", "target_cfg": 9})").get<RunSettings>() == RunSettings{}); // wrong types are ignored, never thrown
    assert(nlohmann::json(nullptr).get<RunSettings>() == RunSettings{});
}

void target_cfg_validation_and_probe_plan() {
    std::string err;
    assert(sanitize_target_cfg("", err) == std::optional<std::string>{""});
    assert(sanitize_target_cfg("  target/stm32f4x.cfg  ", err) == std::optional<std::string>{"target/stm32f4x.cfg"});
    assert(sanitize_target_cfg("board/st_nucleo_f4.cfg", err) == std::optional<std::string>{"board/st_nucleo_f4.cfg"});
    for (const std::string_view bad : {std::string_view{"   "},
                                       std::string_view{"-c shutdown"},
                                       std::string_view{"target/a.cfg\x1a"},
                                       std::string_view{"target/a.cfg\n"},
                                       std::string_view{"target/a.cfg\0x", 14},
                                       std::string_view{"../evil.cfg"},
                                       std::string_view{"target/../../evil.cfg"},
                                       std::string_view{"target\\..\\evil.cfg"},
                                       std::string_view{".."},
                                       std::string_view{"/etc/passwd"},
                                       std::string_view{"\\server\\share"},
                                       std::string_view{"C:/foo.cfg"}}) {
        err.clear();
        assert(!sanitize_target_cfg(bad, err).has_value() && !err.empty());
    }

    const fs::path root = fs::canonical(fs::temp_directory_path()) / "malgrind_probe_plan";
    fs::remove_all(root);
    fs::create_directories(root / "proj/.pio/build/s3");
    std::ofstream(root / "proj/platformio.ini") << "[env:s3]\nplatform = espressif32\nboard = esp32-s3-devkitc-1\n";
    // Minimal Xtensa ELF header (e_machine = 94).
    const unsigned char elf_hdr[20] = {0x7f, 'E', 'L', 'F', 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 94, 0};
    {
        std::ofstream out(root / "proj/.pio/build/s3/firmware.elf", std::ios::binary);
        out.write(reinterpret_cast<const char*>(elf_hdr), sizeof elf_hdr);
    }

    std::string why;
    const auto proj = read_project(root / "proj", why);
    assert(proj.has_value());

    Device probe;
    probe.id = "probe-303a-1001-sn-1";
    probe.kind = DeviceKind::Probe;
    probe.name = "ESP USB JTAG (built-in)";
    probe.title = probe.name;
    probe.usb = os::UsbInfo{"303a", "1001", "USB JTAG", "Espressif", "1", "1-2"};

    // Missing OpenOCD fails clearly when assume_openocd_available is false.
    {
        bool threw = false;
        try {
            (void)make_probe_plan({.home = root / "home", .probe = probe, .project = proj});
        } catch (const std::runtime_error& e) {
            threw = contains(e.what(), "tool-openocd-esp32");
        }
        assert(threw);
    }

    // With assume_openocd_available, infers target_cfg, ELF, command preview, and no-flash note.
    const auto plan = make_probe_plan({
        .home = root / "home",
        .probe = probe,
        .project = proj,
        .assume_openocd_available = true,
    });
    assert(plan.config.target_cfg == "target/esp32s3.cfg");
    assert(plan.config.package == "tool-openocd-esp32");
    assert(plan.elf == root / "proj/.pio/build/s3/firmware.elf");
    assert(contains(plan.command_text, "target/esp32s3.cfg"));
    assert(contains(plan.note, "No firmware will be modified or flashed"));
    assert(contains(plan.summary, "No firmware will be modified or flashed"));
    assert(!plan.targets.empty());

    fs::remove_all(root);
}

void telemetry_settings_and_plan() {
    assert(is_supported_baud(115200) && is_supported_baud(921600) && is_supported_baud(2000000));
    assert(!is_supported_baud(0) && !is_supported_baud(12345));

    std::string err;
    assert(sanitize_telemetry_transport("", err) == std::optional<std::string>{""});
    assert(sanitize_telemetry_transport("  UART1 ", err) == std::optional<std::string>{"uart1"});
    assert(sanitize_telemetry_transport("usb_jtag", err) == std::optional<std::string>{"usb_jtag"});
    for (const std::string_view bad : {std::string_view{"   "}, std::string_view{"-uart0"}, std::string_view{"uart 1"},
                                       std::string_view{"uart1\n"}, std::string_view{"uart1;rm"}}) {
        err.clear();
        assert(!sanitize_telemetry_transport(bad, err).has_value() && !err.empty());
    }

    RunSettings s;
    s.telemetry_transport = "uart1";
    s.telemetry_baud = 460800;
    s.telemetry_tx_pin = 17;
    s.telemetry_rx_pin = 16;
    s.telemetry_device = "usb-serial-2";
    const nlohmann::json j = s;
    assert(j["telemetry_transport"] == "uart1" && j["telemetry_baud"] == 460800 && j["telemetry_tx_pin"] == 17 &&
           j["telemetry_rx_pin"] == 16 && j["telemetry_device"] == "usb-serial-2");
    assert(j.get<RunSettings>() == s);
    assert(nlohmann::json::parse(R"({"telemetry_baud":"fast","telemetry_tx_pin":"x"})").get<RunSettings>() == RunSettings{});

    // make_plan propagates telemetry validation & warnings, and write_plan_files forwards telemetry to sdkconfig.
    World w;
    auto p = w.prepared();
    p.project.boards["a"] = "esp32dev";
    const auto warn_plan = make_plan(p, kAgent, {.telemetry_transport = "uart1", .telemetry_baud = 115200});
    assert(!warn_plan.warning.empty());
    write_plan_files(p, kAgent, warn_plan);
    const auto sdk = slurp(w.project / ".pio/malgrind/sdkconfig.a");
    assert(contains(sdk, "CONFIG_MALGRIND_UART_NUM=1\n") && contains(sdk, "CONFIG_MALGRIND_UART_BAUD=115200\n"));
    assert(!contains(sdk, "CONFIG_ESP_CONSOLE_UART_CUSTOM=y"));
}

void serve_separate_telemetry_device_and_baud() {
    const fs::path root = fs::canonical(fs::temp_directory_path()) / "malgrind_serve_telemetry";
    fs::remove_all(root);
    fs::create_directories(root / "proj");
    std::ofstream(root / "proj/platformio.ini") << "[env:esp32s3]\nplatform = espressif32\nframework = espidf\nboard = esp32-s3-devkitc-1\n";

    // Fake pio + esptool so flash_agent succeeds cleanly without real hardware.
    const fs::path fake_tool = fs::path(MALGRIND_HELPER_ECHO).parent_path() / os::exe_name("fake_tool");
    fs::create_directories(root / "home/bin");
    fs::create_directories(root / "home/.platformio/packages/tool-esptoolpy");
    fs::copy_file(fake_tool, root / "home/bin" / os::exe_name("pio"), fs::copy_options::overwrite_existing);
    std::ofstream(root / "home/.platformio/packages/tool-esptoolpy/esptool.py") << "# fake\n";
    const fs::path penv_py = os::venv_bin(root / "home/.platformio/penv") / os::exe_name("python");
    fs::create_directories(penv_py.parent_path());
    fs::copy_file(fake_tool, penv_py, fs::copy_options::overwrite_existing);

    ScopedEnv save_path("PATH", os::to_utf8(root / "home/bin"));
    ScopedEnv save_core("PLATFORMIO_CORE_DIR", std::nullopt);
    ScopedEnv save_drive("SystemDrive", std::nullopt);

    std::ofstream(root / "fake-telem") << "";
#ifndef _WIN32
    Pty flash_pty;
    const std::string flash_path = flash_pty.slave;
#else
    std::ofstream(root / "fake-flash") << "";
    const std::string flash_path = os::to_utf8(root / "fake-flash");
#endif

    Device flash_dev;
    flash_dev.id = "dev-flash";
    flash_dev.kind = DeviceKind::Serial;
    flash_dev.path = flash_path;
    flash_dev.name = "fake-flash";
    flash_dev.title = "Flash UART";
    flash_dev.access.ok = true;

    Device telem_dev;
    telem_dev.id = "dev-telem";
    telem_dev.kind = DeviceKind::Serial;
    telem_dev.path = os::to_utf8(root / "fake-telem");
    telem_dev.name = "fake-telem";
    telem_dev.title = "Telemetry UART";
    telem_dev.access.ok = true;

    std::mutex mu;
    std::vector<std::pair<std::string, unsigned>> opened;

    ServeOptions opts;
    opts.home = root / "home";
    opts.data_dir = root / "runs";
    opts.backup_dir = root / "backups";
    opts.projects_dir = root / "projects";
    opts.agent_dir = kAgent;
    opts.devices = [=] { return std::vector<Device>{flash_dev, telem_dev}; };
    opts.open_source = [&](const Device& d, unsigned baud) -> std::variant<std::unique_ptr<ByteSource>, os::OpenFailure> {
        {
            std::scoped_lock lk(mu);
            opened.emplace_back(d.id, baud);
        }
        malgrind::HelloPayload hello{};
        hello.arch = malgrind::Arch::Xtensa;
        hello.ncores = 2;
        hello.cpu_hz = 240'000'000;
        hello.agent_ver = 2;
        hello.caps = malgrind::kCapSamples;
        hello.state = 1;
        hello.rate_hz = 997;
        hello.analyses = malgrind::kCapSamples;
        auto src = std::make_unique<MemorySource>(d.path);
        src->push(make_hello_frame(hello));
        return src;
    };

    InPipe in_buf;
    OutPipe out_buf;
    std::istream in_stream(&in_buf);
    std::ostream out_stream(&out_buf);
    std::thread server([&] { (void)serve(in_stream, out_stream, opts); });

    auto call = [&](nlohmann::json req) -> nlohmann::json {
        static int next_id = 1;
        const int id = next_id++;
        req["id"] = id;
        in_buf.push(req.dump());
        for (;;) {
            const auto line = out_buf.next();
            assert(line.has_value() && "server closed unexpectedly");
            const auto msg = nlohmann::json::parse(*line);
            if (msg.contains("id") && msg["id"] == id) return msg;
        }
    };

    // Add project
    const auto added = call({{"cmd", "project_add"}, {"source", "folder"}, {"dir", os::to_utf8(root / "proj")}});
    assert(added["ok"] == true);
    const std::string proj_id = added["result"]["id"].get<std::string>();

    // Probe with custom baud passes baud to open_source; unsupported baud fails.
    const auto p_ok = call({{"cmd", "probe"}, {"device", "dev-telem"}, {"baud", 115200}});
    assert(p_ok["ok"] == true && p_ok["result"]["agent"] == true);
    {
        std::scoped_lock lk(mu);
        assert(!opened.empty() && opened.back() == std::make_pair(std::string("dev-telem"), 115200u));
    }
    const auto p_bad = call({{"cmd", "probe"}, {"device", "dev-telem"}, {"baud", 12345}});
    assert(p_bad["ok"] == false);

    // run_plan exposes telemetry metadata and validates telemetry_device.
    const auto rp = call({{"cmd", "run_plan"}, {"project", proj_id}, {"device", "dev-flash"}, {"mode", "new_run"}});
    assert(rp["ok"] == true && rp["result"]["error"] == "");
    assert(rp["result"]["detected"]["telemetry_transport"] == "uart0");
    assert(rp["result"]["detected"]["telemetry_baud"] == 921600);
    assert(rp["result"]["supported_bauds"].is_array() && !rp["result"]["supported_bauds"].empty());
    assert(rp["result"]["telemetry_options"].is_array() && rp["result"]["telemetry_options"].size() == 4);

    const auto rp_bad = call({{"cmd", "run_plan"},
                              {"project", proj_id},
                              {"device", "dev-flash"},
                              {"mode", "new_run"},
                              {"settings", {{"telemetry_device", "missing-port"}}}});
    assert(rp_bad["ok"] == true && contains(rp_bad["result"]["error"].get<std::string>(), "missing-port"));

#ifndef _WIN32
    // new_run with separate telemetry_device opens telemetry on dev-telem at 115200 and records flash vs telemetry ports.
    const auto run_res = call({{"cmd", "new_run"},
                               {"project", proj_id},
                               {"device", "dev-flash"},
                               {"name", "separate-telem"},
                               {"settings",
                                {{"telemetry_transport", "uart1"},
                                 {"telemetry_baud", 115200},
                                 {"telemetry_tx_pin", 17},
                                 {"telemetry_rx_pin", 16},
                                 {"telemetry_device", "dev-telem"}}}});
    assert(run_res["ok"] == true);
    const auto& run = run_res["result"]["run"];
    assert(run["port"] == "fake-flash" && run["device_id"] == "dev-flash");
    assert(run["telemetry_port"] == "fake-telem" && run["telemetry_device_id"] == "dev-telem");
    {
        std::scoped_lock lk(mu);
        assert(!opened.empty() && opened.back() == std::make_pair(std::string("dev-telem"), 115200u));
    }

    // Stop run and verify remember_settings kept target telemetry settings but cleared telemetry_device.
    assert(call({{"cmd", "stop"}})["ok"] == true);
    const auto projs = call({{"cmd", "projects"}});
    assert(projs["ok"] == true && projs["result"].size() == 1);
    const auto& last = projs["result"][0]["last_settings"];
    assert(last["telemetry_transport"] == "uart1");
    assert(last["telemetry_baud"] == 115200);
    assert(last["telemetry_tx_pin"] == 17);
    assert(last["telemetry_rx_pin"] == 16);
    assert(last["telemetry_device"] == "");
#endif

    // Attach passes settings.telemetry_baud.
    const auto att = call({{"cmd", "attach"},
                           {"device", "dev-telem"},
                           {"name", "attach-custom-baud"},
                           {"settings", {{"telemetry_baud", 460800}}}});
    assert(att["ok"] == true);
    {
        std::scoped_lock lk(mu);
        assert(!opened.empty() && opened.back() == std::make_pair(std::string("dev-telem"), 460800u));
    }
    assert(call({{"cmd", "stop"}})["ok"] == true);

    in_buf.close();
    server.join();
    fs::remove_all(root);
}

} // namespace

int main() {
    split_and_join_agree();
    defaults_are_the_detected_commands();
    settings_change_both_commands();
    the_rate_is_written_into_the_sdkconfig();
    a_build_made_with_other_agent_files_is_started_clean();
    an_override_replaces_the_line_but_not_the_agent();
    bad_settings_name_the_field();
    a_plan_writes_nothing();
    settings_survive_json();
    target_cfg_validation_and_probe_plan();
    telemetry_settings_and_plan();
    serve_separate_telemetry_device_and_baud();
    std::puts("settings ok");
}
