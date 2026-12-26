// PlatformIO integration self-check: project parsing, the sdkconfig merge, the build invocation and process output.
#include "env.hpp"
#include "families/esp32.hpp"
#include "ops.hpp"
#include "os/paths.hpp"
#include "os/process.hpp"
#include "os/tools.hpp"
#include "pio.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <thread>

using namespace malgrind::host;
namespace fs = std::filesystem;

namespace {

bool contains(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }
bool any_contains(const std::vector<std::string>& v, std::string_view part) {
    return std::ranges::any_of(v, [&](const std::string& s) { return contains(s, part); });
}
fs::path fresh(const char* name) {
    // canonical: on macOS /tmp and /var are symlinks, and the current directory is reported without them
    const auto p = (fs::canonical(fs::temp_directory_path()) / os::from_utf8(name)).lexically_normal();
    fs::remove_all(p);
    fs::create_directories(p);
    return p;
}
void write(const fs::path& file, std::string_view text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << text;
}
std::string slurp(const fs::path& file) {
    std::ifstream in(file);
    return {std::istreambuf_iterator<char>(in), {}};
}

void read_envs() {
    const auto dir = fresh("malgrind_pio_a");
    write(dir / "platformio.ini", "[platformio]\ndefault_envs = b, a\n[env:a]\nboard = x\n[env:b]\n[env]\nfoo = 1\n");
    std::string why;
    const auto p = read_project(dir, why);
    assert(p && p->dir == dir && p->envs == (std::vector<std::string>{"a", "b"}) && p->default_env == "b"); // bare [env] is no env
    assert(p->boards.at("a") == "x" && !p->boards.contains("b"));

    write(dir / "platformio.ini",
          "[env]\nboard = shared_board\nboard_build.mcu = esp32\n"
          "[env:s3]\nplatform = espressif32\nboard = esp32-s3-devkitc-1\nboard_build.mcu = esp32s3\n"
          "[env:base]\nplatform = espressif32\n");
    const auto bm = read_project(dir, why);
    assert(bm);
    assert(bm->boards.at("s3") == "esp32-s3-devkitc-1" && bm->mcus.at("s3") == "esp32s3");
    assert(bm->boards.at("base") == "shared_board" && bm->mcus.at("base") == "esp32");

    write(dir / "platformio.ini", "[env:only]\n");
    assert(read_project(dir, why)->default_env == "only");

    assert(!read_project(dir / "missing", why) && contains(why, "platformio.ini"));
    assert(!read_project({}, why) && contains(why, "not ready")); // a project still being cloned has no folder
    write(dir / "empty/platformio.ini", "[platformio]\n");
    assert(!read_project(dir / "empty", why) && contains(why, "[env:"));

    // PlatformIO project reading itself allows spaces; chip families (such as ESP-IDF) reject them if required
    write(dir / "my proj/platformio.ini", "[env:a]\n");
    const auto with_space = read_project(dir / "my proj", why);
    assert(with_space && with_space->dir == dir / "my proj");
    fs::remove_all(dir);
}

// pio runs with `-d <project>` and so changes directory: no path it is given may depend on where we run.
// The agent is an ESP-IDF component: other frameworks and chips build and flash fine, and then show nothing.
void unsupported_projects_are_refused() {
    const auto dir = fresh("malgrind_pio_fw");
    ScopedEnv save_path("PATH", os::to_utf8(dir / "bin"));
    ScopedEnv save_core("PLATFORMIO_CORE_DIR", std::nullopt);
    ScopedEnv save_drive("SystemDrive", std::nullopt);
    fs::create_directories(dir / "bin");
    fs::copy_file(MALGRIND_FAKE_TOOL, dir / "bin" / os::exe_name("pio"), fs::copy_options::overwrite_existing);
    const auto prepare = [&](const char* ini, const char* env, const fs::path& proj_dir = {}) {
        const fs::path target = proj_dir.empty() ? dir : proj_dir;
        write(target / "platformio.ini", ini);
        try {
            (void)prepare_project(dir, target, env, "/dev/ttyUSB0");
            return std::string("ok");
        } catch (const std::exception& e) {
            return std::string(e.what());
        }
    };
    assert(prepare("[env:a]\nplatform = espressif32\nframework = espidf\n", "a") == "ok");
    assert(prepare("[env:a]\nplatform = espressif32@6.9.0\nframework = arduino, espidf\n", "a") == "ok"); // IDF with Arduino as a component
    assert(contains(prepare("[env:a]\nboard = esp32dev\n", "a"), "platform"));
    assert(prepare("[env]\nframework = espidf\n[env:a]\nplatform = espressif32\n", "a") == "ok"); // the shared [env] section counts
    assert(prepare("[env:base_stm]\nplatform = ststm32\nframework = stm32cube\n[env:a]\nextends = env:base_stm\n", "a") == "ok");
    assert(prepare("[env:base_rp]\nplatform = raspberrypi\nframework = arduino\n[env:a]\nextends = env:base_rp\n", "a") == "ok");
    assert(contains(prepare("[env:a]\nplatform = espressif32\nframework = arduino\n", "a"), "arduino"));
    assert(contains(prepare("[env:a]\nplatform = espressif32\nframework = arduino\n[env:b]\nframework = espidf\n", "a"), "espidf")); // per env
    assert(prepare("[env:a]\nplatform = ststm32\nframework = stm32cube\n", "a") == "ok");
    assert(prepare("[env:a]\nplatform = ststm32\nframework = arduino\n", "a") == "ok");
    assert(contains(prepare("[env:a]\nplatform = ststm32\nframework = libopencm3\n", "a"), "stm32cube"));
    assert(prepare("[env:a]\nplatform = raspberrypi\nframework = arduino\n", "a") == "ok");
    assert(prepare("[env:a]\nplatform = https://github.com/maxgerhardt/platform-raspberrypi.git\nframework = picosdk\n",
                   "a") == "ok");
    assert(contains(prepare("[env:a]\nplatform = raspberrypi\nframework = mbed\n", "a"), "picosdk"));
    assert(contains(prepare("[env:a]\nplatform = atmelavr\nframework = arduino\n", "a"), "ESP32"));
    assert(contains(prepare("[env:a]\nplatform = espressif32\n", "missing"), "no environment"));
    assert(contains(prepare("[env:a]\nplatform = espressif32\nframework = espidf\n", "a", dir / "my proj"), "space"));
    fs::remove_all(dir);
}

void relative_paths_become_absolute() {
    const auto dir = fresh("malgrind_pio_rel");
    write(dir / "proj/platformio.ini", "[env:esp32dev]\n");
    write(dir / "agent-copy/agent/esp32/inject.py", "");
    write(dir / "agent-copy/agent/esp32/sdkconfig.agent", "CONFIG_X=1\n");
    const auto saved = fs::current_path();
    fs::current_path(dir);

    std::string why;
    const auto p = read_project("proj", why);
    assert(p && p->dir == dir / "proj");

    const auto inv = agent_build("/opt/pio", *p, "esp32dev", "/dev/ttyUSB0", "agent-copy"); // a relative --agent-dir too
    for (const auto& entry : inv.env) {
        const auto value = entry.substr(entry.find('=') + 1);
        const auto path_str = value.starts_with("pre:") ? value.substr(4) : value;
        assert(os::from_utf8(path_str).is_absolute()); // every path in the environment is absolute
    }
    assert(os::from_utf8(inv.argv[3]).is_absolute());

    fs::current_path(dir / "proj");
    const auto here = read_project(".", why);
    assert(here && here->dir == dir / "proj"); // neither "/." nor a trailing "/"
    fs::current_path(saved);
    fs::remove_all(dir);
}

void merge_keeps_user_keys() {
    const auto agent = slurp(fs::path(MALGRIND_SOURCE_DIR) / "agent/esp32/sdkconfig.agent");
    assert(contains(agent, "CONFIG_GPTIMER_ISR_IRAM_SAFE=y"));
    assert(!contains(agent, "CONFIG_ESP_CONSOLE_UART_")); // console overrides are emitted dynamically by write_agent_sdkconfig
    const auto merged = merge_sdkconfig("CONFIG_A=1\n# CONFIG_GPTIMER_ISR_IRAM_SAFE is not set\nCONFIG_ESP_CONSOLE_UART_BAUDRATE=115200\n"
                                        "CONFIG_ESP_CONSOLE_UART_DEFAULT=y\n# CONFIG_B is not set",
                                        agent + "\n# CONFIG_ESP_CONSOLE_UART_DEFAULT is not set\nCONFIG_ESP_CONSOLE_UART_CUSTOM=y\n"
                                                "CONFIG_ESP_CONSOLE_UART_BAUDRATE=921600\n");
    assert(contains(merged, "CONFIG_A=1\n") && contains(merged, "# CONFIG_B is not set\n")); // user keys survive
    assert(contains(merged, "CONFIG_GPTIMER_ISR_IRAM_SAFE=y\n") && contains(merged, "CONFIG_ESP_CONSOLE_UART_BAUDRATE=921600\n"));
    assert(contains(merged, "# CONFIG_ESP_CONSOLE_UART_DEFAULT is not set\n") && contains(merged, "CONFIG_ESP_CONSOLE_UART_CUSTOM=y\n"));
    assert(!contains(merged, "115200") && !contains(merged, "IRAM_SAFE is not set") && !contains(merged, "UART_DEFAULT=y"));
    assert(merge_sdkconfig("", agent).ends_with("\n") && merge_sdkconfig("X", "CONFIG_Y=1\n") == "X\nCONFIG_Y=1\n");
}

void write_agent_sdkconfig_transports() {
    const auto dir = fresh("malgrind_pio_transports");
    write(dir / "platformio.ini", "[env:s3]\nplatform = espressif32\nframework = espidf\nboard = esp32-s3-devkitc-1\n");
    const ProjectInfo project{dir, {"s3"}, "s3"};
    const fs::path agent = fs::absolute(MALGRIND_SOURCE_DIR).lexically_normal();
    const auto out = dir / ".pio/malgrind/sdkconfig.s3";

    // 1. Default UART0 shares console at configured baud.
    write(dir / "sdkconfig.s3", "CONFIG_ESP_CONSOLE_UART_DEFAULT=y\n");
    RunSettings s;
    s.telemetry_transport = "uart0";
    s.telemetry_baud = 115200;
    write_agent_sdkconfig(project, "s3", agent, s);
    {
        const auto txt = slurp(out);
        assert(contains(txt, "# CONFIG_ESP_CONSOLE_UART_DEFAULT is not set\n"));
        assert(contains(txt, "CONFIG_ESP_CONSOLE_UART_CUSTOM=y\n"));
        assert(contains(txt, "CONFIG_ESP_CONSOLE_UART_NUM=0\n"));
        assert(contains(txt, "CONFIG_ESP_CONSOLE_UART_BAUDRATE=115200\n"));
        assert(contains(txt, "CONFIG_MALGRIND_TRANSPORT_UART=y\n"));
        assert(contains(txt, "# CONFIG_MALGRIND_TRANSPORT_USB_SERIAL_JTAG is not set\n"));
        assert(contains(txt, "CONFIG_MALGRIND_UART_NUM=0\n"));
        assert(contains(txt, "CONFIG_MALGRIND_UART_BAUD=115200\n"));
        assert(contains(txt, "CONFIG_MALGRIND_UART_TX_GPIO=-1\n"));
        assert(contains(txt, "CONFIG_MALGRIND_UART_RX_GPIO=-1\n"));
    }

    // 2. UART0 when user console is USB-Serial-JTAG: no console UART override emitted.
    write(dir / "sdkconfig.s3", "CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y\n");
    write_agent_sdkconfig(project, "s3", agent, s);
    {
        const auto txt = slurp(out);
        assert(contains(txt, "CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y\n"));
        assert(!contains(txt, "CONFIG_ESP_CONSOLE_UART_CUSTOM"));
        assert(!contains(txt, "CONFIG_ESP_CONSOLE_UART_BAUDRATE"));
        assert(contains(txt, "CONFIG_MALGRIND_UART_NUM=0\n"));
    }

    // 3. UART1 with custom pins: zero CONFIG_ESP_CONSOLE_* overrides.
    write(dir / "sdkconfig.s3", "CONFIG_ESP_CONSOLE_UART_DEFAULT=y\n");
    RunSettings u1;
    u1.telemetry_transport = "uart1";
    u1.telemetry_baud = 460800;
    u1.telemetry_tx_pin = 17;
    u1.telemetry_rx_pin = 16;
    write_agent_sdkconfig(project, "s3", agent, u1);
    {
        const auto txt = slurp(out);
        assert(contains(txt, "CONFIG_ESP_CONSOLE_UART_DEFAULT=y\n"));
        assert(!contains(txt, "CONFIG_ESP_CONSOLE_UART_CUSTOM"));
        assert(contains(txt, "CONFIG_MALGRIND_TRANSPORT_UART=y\n"));
        assert(contains(txt, "CONFIG_MALGRIND_UART_NUM=1\n"));
        assert(contains(txt, "CONFIG_MALGRIND_UART_BAUD=460800\n"));
        assert(contains(txt, "CONFIG_MALGRIND_UART_TX_GPIO=17\n"));
        assert(contains(txt, "CONFIG_MALGRIND_UART_RX_GPIO=16\n"));
    }

    // 4. USB-Serial-JTAG without user USJ console disables secondary USJ console.
    RunSettings usj;
    usj.telemetry_transport = "usb_jtag";
    write_agent_sdkconfig(project, "s3", agent, usj);
    {
        const auto txt = slurp(out);
        assert(contains(txt, "CONFIG_MALGRIND_TRANSPORT_USB_SERIAL_JTAG=y\n"));
        assert(contains(txt, "# CONFIG_MALGRIND_TRANSPORT_UART is not set\n"));
        assert(contains(txt, "CONFIG_ESP_CONSOLE_SECONDARY_NONE=y\n"));
        assert(contains(txt, "# CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG is not set\n"));
    }

    // 5. USB-Serial-JTAG with user USJ console keeps secondary console keys untouched.
    write(dir / "sdkconfig.s3", "CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y\n");
    write_agent_sdkconfig(project, "s3", agent, usj);
    {
        const auto txt = slurp(out);
        assert(contains(txt, "CONFIG_MALGRIND_TRANSPORT_USB_SERIAL_JTAG=y\n"));
        assert(!contains(txt, "CONFIG_ESP_CONSOLE_SECONDARY_NONE=y"));
    }

    fs::remove_all(dir);
}

void agent_build_leaves_the_project_alone() {
    const auto dir = fresh("malgrind_pio_\xc3\xa4/proj"); // non-ASCII, still one argv element and never a shell string
    write(dir / "sdkconfig.esp32dev", "CONFIG_A=1\nCONFIG_ESP_CONSOLE_UART_BAUDRATE=115200\n");
    write(dir / "platformio.ini", "[env:esp32dev]\n");
    const auto before = slurp(dir / "sdkconfig.esp32dev");
    const ProjectInfo project{dir, {"esp32dev"}, "esp32dev"};
    const fs::path agent = fs::absolute(MALGRIND_SOURCE_DIR).lexically_normal();
    const auto inv = agent_build("/opt/pio", project, "esp32dev", "/dev/ttyUSB0", agent);

    assert(inv.argv == (std::vector<std::string>{"/opt/pio", "run", "-d", os::to_utf8(dir), "-e", "esp32dev", "-t", "upload",
                                                 "--upload-port", "/dev/ttyUSB0"}));
    assert(std::ranges::find(inv.env, "PLATFORMIO_BUILD_DIR=" +
                                          os::to_utf8((dir / ".pio" / "malgrind" / "build").lexically_normal())) !=
           inv.env.end());
    assert(std::ranges::find(inv.env, "PLATFORMIO_EXTRA_SCRIPTS=pre:" +
                                          os::to_utf8((agent / "agent" / "esp32" / "inject.py").lexically_normal())) !=
           inv.env.end());
    assert(std::ranges::find(inv.env, "MALGRIND_AGENT_DIR=" +
                                          os::to_utf8((agent / "agent" / "esp32").lexically_normal())) !=
           inv.env.end());
    assert(std::ranges::find(inv.env, "MALGRIND_SDKCONFIG=" +
                                          os::to_utf8((dir / ".pio" / "malgrind" / "sdkconfig.esp32dev").lexically_normal())) !=
           inv.env.end());

    const auto merged = slurp(dir / ".pio/malgrind/sdkconfig.esp32dev");
    assert(contains(merged, "CONFIG_A=1") && contains(merged, "BAUDRATE=921600") && !contains(merged, "115200"));
    assert(slurp(dir / "sdkconfig.esp32dev") == before); // the user's own file is untouched
    assert(fs::exists(dir / ".pio/malgrind/sdkconfig.esp32dev") && !fs::exists(dir / ".pio/malgrind/build")); // the seed is not in the dir pio wipes
    assert(agent_elf(project, "esp32dev") == dir / ".pio/malgrind/build/esp32dev/firmware.elf");
    fs::remove_all(dir.parent_path());
}

void build_without_upload_and_stable_sdkconfig() {
    const auto dir = fresh("malgrind_pio_noup");
    write(dir / "platformio.ini", "[env:esp32dev]\n");
    const ProjectInfo project{dir, {"esp32dev"}, "esp32dev"};
    const auto build = agent_build("/opt/pio", project, "esp32dev", "/dev/ttyUSB0", MALGRIND_SOURCE_DIR, false);
    assert(!any_contains(build.argv, "upload") && !any_contains(build.argv, "ttyUSB0") && any_contains(build.argv, "esp32dev"));
    const auto sdkconfig = dir / ".pio/malgrind/sdkconfig.esp32dev";
    const auto stamp = fs::last_write_time(sdkconfig);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto upload = agent_build("/opt/pio", project, "esp32dev", "/dev/ttyUSB0", MALGRIND_SOURCE_DIR);
    assert(any_contains(upload.argv, "upload") && build.env == upload.env);
    assert(fs::last_write_time(sdkconfig) == stamp); // same content: not rewritten, so IDF does not rebuild everything
    fs::remove_all(dir);
}

void plain_flash_has_no_agent() {
    const ProjectInfo project{"/tmp/proj", {"esp32dev"}, "esp32dev"};
    const auto inv = plain_flash("/opt/pio", project, "esp32dev", "/dev/ttyUSB0");
    assert(inv.argv.size() == 10 && inv.argv[0] == "/opt/pio" && inv.argv[8] == "--upload-port");
    assert(inv.env.empty() && !any_contains(inv.argv, "malgrind"));
}

void find_pio_fallback() {
    ScopedEnv save_path("PATH", std::nullopt);
    ScopedEnv save_core("PLATFORMIO_CORE_DIR", std::nullopt);
    ScopedEnv save_drive("SystemDrive", std::nullopt);
    const auto home = fresh("malgrind_pio_home");
    assert(!find_pio(home));
    const auto pio = os::venv_bin(home / ".platformio" / "penv") / os::exe_name("pio");
    write(pio, "");
    assert(find_pio(home) == pio);
    fs::remove_all(home);
}

void run_lines_streams() {
    std::vector<std::string> lines;
    const int code = os::run_lines(
        {MALGRIND_FAKE_TOOL, "a"},
        {"FAKE_TOOL_ROLE=echo", "FAKE_OUT=1", "FAKE_ERR=b", "FAKE_RAW=p1\rp2\n", "FAKE_EXIT=3"},
        [&](std::string_view line) { lines.emplace_back(line); });
    assert(code == 3 && lines == (std::vector<std::string>{"1", "a", "b", "p1", "p2"})); // \r splits progress lines too
    assert(os::run_lines({"/no/such/program"}, {}, [](std::string_view) {}) != 0);
}

void esptool_command_line() {
    ScopedEnv save_core("PLATFORMIO_CORE_DIR", std::nullopt);
    ScopedEnv save_drive("SystemDrive", std::nullopt);
    const auto home = fresh("malgrind_pio_esptool");
    write(home / "pio", "#!/usr/bin/env python3\n");
    assert(!esptool(home / "pio", home, "/dev/ttyUSB0", 921600, {"chip_id"})); // no esptool package yet
    write(home / ".platformio" / "packages" / "tool-esptoolpy" / "esptool.py", "");
    const auto script = os::to_utf8(home / ".platformio" / "packages" / "tool-esptoolpy" / "esptool.py");
    if constexpr (os::kind() != os::Kind::Windows) {
        const auto inv = esptool(home / "pio", home, "/dev/ttyUSB0", 921600, {"read_flash", "0", "4096", "out.bin"});
        assert(inv && inv->env.empty());
        // the interpreter is the two words of the shebang line, then the script, the connection, the command
        assert((inv->argv == std::vector<std::string>{"/usr/bin/env", "python3", script, "--port", "/dev/ttyUSB0", "--baud", "921600",
                                                      "read_flash", "0", "4096", "out.bin"}));
        write(home / "notscript", "binary");
        assert(!esptool(home / "notscript", home, "p", 921600, {}));
    }
    const auto penv_py = os::venv_bin(home / ".platformio" / "penv") / os::exe_name("python");
    write(penv_py, "");
    const auto inv = esptool(home / "pio", home, "/dev/ttyUSB0", 921600, {"read_flash", "0", "4096", "out.bin"});
    assert(inv && inv->env.empty());
    assert((inv->argv == std::vector<std::string>{os::to_utf8(penv_py), script, "--port", "/dev/ttyUSB0", "--baud", "921600",
                                                  "read_flash", "0", "4096", "out.bin"}));
    fs::remove_all(home);
}

// espressif32 9.x has tool-esptool (esptool 5 as a program), not tool-esptoolpy (a Python script).
void esptool_program_package() {
    ScopedEnv save_core("PLATFORMIO_CORE_DIR", std::nullopt);
    ScopedEnv save_drive("SystemDrive", std::nullopt);
    const auto home = fresh("malgrind_pio_esptool5");
    const auto exe = home / ".platformio" / "packages" / "tool-esptool" / os::exe_name("esptool");
    write(exe, "");
    const auto inv = esptool(home / "pio", home, "COM3", 460800, {"flash_id"}); // no Python needed
    assert(inv && inv->env.empty());
    assert((inv->argv == std::vector<std::string>{os::to_utf8(exe), "--port", "COM3", "--baud", "460800", "flash_id"}));
    fs::remove_all(home);
}

void extends_and_comments() {
    const auto dir = fresh("malgrind_pio_ext");
    std::string why;

    // Single-hop, multi-hop through a non-env section, child override, multi-parent and multi-line extends
    write(dir / "platformio.ini",
          "; full-line semicolon comment\n"
          "# full-line hash comment\n"
          "[platformio] ; section comment\n"
          "default_envs = ; inline comment\n"
          "  # comment inside multiline value\n"
          "  leaf, child\n"
          "[env]\n"
          "board_build.mcu = fallback_mcu ; global fallback\n"
          "[common] # shared non-env section\n"
          "platform = ststm32 ; trailing semicolon\n"
          "framework = stm32cube # trailing hash\n"
          "board = nucleo_f401re\n"
          "[env:mid]\n"
          "extends = common\n"
          "board = nucleo_f446re\n"
          "[env:leaf] ; env header comment\n"
          "extends = env:mid\n"
          "board_build.mcu = stm32f446re\n"
          "[env:first]\n"
          "platform = raspberrypi\n"
          "[env:second]\n"
          "platform = espressif32\n"
          "framework = arduino\n"
          "[env:child]\n"
          "extends =\n"
          "  env:first,\n"
          "  env:second\n"
          "board = pico\n"
          "[env:git_url]\n"
          "platform = https://github.com/maxgerhardt/platform-raspberrypi.git#main ; keep #main fragment\n"
          "framework = picosdk\n");
    const auto p = read_project(dir, why);
    assert(p);
    assert(p->default_env == "leaf");
    assert(p->platforms.at("leaf") == "ststm32");
    assert(p->frameworks.at("leaf") == "stm32cube");
    assert(p->boards.at("leaf") == "nucleo_f446re"); // mid overrides common
    assert(p->mcus.at("leaf") == "stm32f446re"); // leaf overrides [env]
    assert(p->boards.at("mid") == "nucleo_f446re");
    assert(p->mcus.at("mid") == "fallback_mcu");
    assert(p->platforms.at("child") == "raspberrypi"); // left-to-right precedence: env:first wins
    assert(p->frameworks.at("child") == "arduino"); // falls through to env:second
    assert(p->boards.at("child") == "pico");
    assert(p->platforms.at("git_url") == "https://github.com/maxgerhardt/platform-raspberrypi.git#main");
    assert(p->frameworks.at("git_url") == "picosdk");

    // Cycle guard: 2-node cycle and self-cycle terminate and still fall back to [env]
    write(dir / "platformio.ini",
          "[env]\nplatform = espressif32\n"
          "[env:a]\nextends = env:b\n"
          "[env:b]\nextends = env:a\n"
          "[env:self]\nextends = env:self\n");
    const auto cyc = read_project(dir, why);
    assert(cyc);
    assert(cyc->platforms.at("a") == "espressif32");
    assert(cyc->platforms.at("b") == "espressif32");
    assert(cyc->platforms.at("self") == "espressif32");
    assert(!cyc->frameworks.contains("a"));

    fs::remove_all(dir);
}

} // namespace

int main() {
    read_envs();
    extends_and_comments();
    unsupported_projects_are_refused();
    relative_paths_become_absolute();
    merge_keeps_user_keys();
    write_agent_sdkconfig_transports();
    agent_build_leaves_the_project_alone();
    build_without_upload_and_stable_sdkconfig();
    plain_flash_has_no_agent();
    find_pio_fallback();
    run_lines_streams();
    esptool_command_line();
    esptool_program_package();
    std::puts("pio ok");
}
