#include "os/tools.hpp"

#include "os/process.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;

namespace malgrind::host::os {

namespace {

bool contains_icase(std::string_view haystack, std::string_view needle) {
    return !std::ranges::search(haystack, needle, [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            }).empty();
}

bool starts_with_icase(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(text[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool is_unconfigured_macos_python_shim(const fs::path& candidate) {
    if constexpr (kind() == Kind::MacOS) {
        if (candidate == "/usr/bin/python3") {
            // /usr/bin/python3 is an Xcode CLT shim that triggers a GUI install prompt when CLT is absent.
            return capture({"/usr/bin/xcode-select", "-p"}).empty();
        }
    }
    (void)candidate;
    return false;
}

std::vector<fs::path> windows_extra_python_dirs() {
    std::vector<fs::path> dirs;
    if (const auto local_app_data = get_env("LOCALAPPDATA"); local_app_data && !local_app_data->empty()) {
        const fs::path py_root = from_utf8(*local_app_data) / "Programs/Python";
        std::error_code ec;
        if (fs::is_directory(py_root, ec)) {
            std::vector<fs::path> versions;
            for (const auto& entry : fs::directory_iterator(py_root, ec)) {
                if (entry.is_directory(ec) && starts_with_icase(entry.path().filename().string(), "Python3")) {
                    versions.push_back(entry.path());
                }
            }
            std::ranges::sort(versions, std::greater<>{});
            dirs.insert(dirs.end(), versions.begin(), versions.end());
        }
    }
    if (const auto user_profile = get_env("USERPROFILE"); user_profile && !user_profile->empty()) {
        dirs.push_back(from_utf8(*user_profile) / ".local/bin");
    }
    return dirs;
}

} // namespace

std::vector<fs::path> macos_extra_bin_dirs() {
    if (const auto only = get_env("MALGRIND_EXTRA_BIN_DIRS")) return split_path_list(*only); // tests isolate from the runner's Homebrew
    std::vector<fs::path> dirs = {"/opt/homebrew/bin", "/usr/local/bin"};
    std::error_code ec;
    const fs::path py_versions("/Library/Frameworks/Python.framework/Versions");
    if (fs::is_directory(py_versions, ec)) {
        std::vector<fs::path> fw_dirs;
        for (const auto& entry : fs::directory_iterator(py_versions, ec)) {
            if (entry.is_directory(ec)) fw_dirs.push_back(entry.path() / "bin");
        }
        std::ranges::sort(fw_dirs, std::greater<>{});
        dirs.insert(dirs.end(), fw_dirs.begin(), fw_dirs.end());
    }
    return dirs;
}

std::vector<fs::path> platformio_core_dirs(const fs::path& home) {
    std::vector<fs::path> dirs;
    auto add_if_dir = [&](const fs::path& dir) {
        std::error_code ec;
        if (dir.empty() || !fs::is_directory(dir, ec)) return;
        for (const auto& existing : dirs) {
            std::error_code eq_ec;
            if (fs::equivalent(existing, dir, eq_ec) ||
                (eq_ec && existing.lexically_normal() == dir.lexically_normal())) {
                return;
            }
        }
        dirs.push_back(dir);
    };

    if (const auto env_dir = get_env("PLATFORMIO_CORE_DIR"); env_dir && !env_dir->empty()) {
        add_if_dir(from_utf8(*env_dir));
    }
    if (!home.empty()) {
        add_if_dir(home / ".platformio");
    }
    if constexpr (kind() == Kind::Windows) {
        if (const auto drive = get_env("SystemDrive"); drive && !drive->empty()) {
            std::string root = *drive;
            if (root.back() != '\\' && root.back() != '/') root.push_back('\\');
            add_if_dir(from_utf8(root) / ".platformio");
        }
    }
    return dirs;
}

fs::path venv_bin_for(Kind os_kind, const fs::path& venv) {
    return venv / (os_kind == Kind::Windows ? "Scripts" : "bin");
}

fs::path venv_bin(const fs::path& venv) {
    return venv_bin_for(kind(), venv);
}

std::optional<std::vector<std::string>> find_python() {
    if constexpr (kind() == Kind::Windows) {
        auto check_dir = [](const fs::path& dir) -> std::optional<std::vector<std::string>> {
            for (const char* exe : {"python3.exe", "python.exe"}) {
                const fs::path cand = dir / exe;
                // WindowsApps holds zero-byte Microsoft Store aliases that open the Store instead of Python.
                if (contains_icase(to_utf8(cand), "windowsapps")) continue;
                std::error_code ec;
                if (fs::is_regular_file(cand, ec)) return std::vector<std::string>{to_utf8(cand)};
            }
            return std::nullopt;
        };
        if (const auto path = get_env("PATH")) {
            for (const auto& dir : split_path_list(*path)) {
                if (auto found = check_dir(dir)) return found;
            }
        }
        for (const auto& dir : windows_extra_python_dirs()) {
            if (auto found = check_dir(dir)) return found;
        }
        if (const auto py = find_in_path("py")) {
            const std::string py_utf8 = to_utf8(*py);
            if (!capture({py_utf8, "-3", "--version"}).empty()) {
                return std::vector<std::string>{py_utf8, "-3"};
            }
        }
        return std::nullopt;
    } else {
        if constexpr (kind() == Kind::MacOS) {
            // Prefer Homebrew and python.org framework installs over the /usr/bin/python3 CLT shim.
            for (const auto& dir : macos_extra_bin_dirs()) {
                for (const char* name : {"python3", "python"}) {
                    const fs::path cand = dir / name;
                    std::error_code ec;
                    if (fs::is_regular_file(cand, ec)) return std::vector<std::string>{to_utf8(cand)};
                }
            }
        }
        if (const auto py3 = find_in_path("python3"); py3 && !is_unconfigured_macos_python_shim(*py3)) {
            return std::vector<std::string>{to_utf8(*py3)};
        }
        if (const auto py = find_in_path("python")) return std::vector<std::string>{to_utf8(*py)};
        return std::nullopt;
    }
}

std::optional<std::vector<std::string>> pio_python(const fs::path& home, const fs::path& pio) {
    const auto py_name = exe_name("python");
    for (const auto& core : platformio_core_dirs(home)) {
        const fs::path py = venv_bin(core / "penv") / py_name;
        std::error_code ec;
        if (fs::exists(py, ec)) return std::vector<std::string>{to_utf8(py)};
    }
    if constexpr (kind() == Kind::Windows) {
        if (!pio.empty()) {
            std::error_code ec;
            const fs::path sibling = pio.parent_path() / py_name;
            if (fs::is_regular_file(sibling, ec)) return std::vector<std::string>{to_utf8(sibling)};
            const fs::path parent_py = pio.parent_path().parent_path() / py_name;
            if (fs::is_regular_file(parent_py, ec)) return std::vector<std::string>{to_utf8(parent_py)};
        }
        for (const auto& dir : windows_extra_python_dirs()) {
            for (const char* exe : {"python3.exe", "python.exe"}) {
                const fs::path cand = dir / exe;
                if (contains_icase(to_utf8(cand), "windowsapps")) continue;
                std::error_code ec;
                if (fs::is_regular_file(cand, ec)) return std::vector<std::string>{to_utf8(cand)};
            }
        }
        if (const auto py = find_in_path("py")) {
            const std::string py_utf8 = to_utf8(*py);
            if (!capture({py_utf8, "-3", "--version"}).empty()) {
                return std::vector<std::string>{py_utf8, "-3"};
            }
        }
    } else {
        if (pio.empty()) return std::nullopt;
        std::ifstream script(pio);
        std::string shebang;
        if (!std::getline(script, shebang) || !shebang.starts_with("#!")) return std::nullopt;
        std::vector<std::string> cmd;
        std::istringstream words(shebang.substr(2));
        for (std::string w; words >> w;) cmd.push_back(std::move(w));
        if (!cmd.empty()) return cmd;
    }
    return std::nullopt;
}

std::string python_hint() {
    if constexpr (kind() == Kind::Windows) return "install Python 3 from python.org";
    if constexpr (kind() == Kind::MacOS) return "install Python 3 (for example with Homebrew or from python.org)";
    return "install Python 3 with the venv module (for example: sudo apt install python3 python3-venv)";
}

} // namespace malgrind::host::os
