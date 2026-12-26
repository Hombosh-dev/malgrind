#include "pio.hpp"

#include "os/paths.hpp"
#include "os/process.hpp"
#include "os/tools.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

namespace fs = std::filesystem;

namespace malgrind::host {

namespace {

// pio runs with `-d <project>`, which changes its directory: every path handed to it must be absolute.
fs::path absolute_path(const fs::path& path) {
    std::error_code ec;
    auto abs = fs::absolute(path, ec).lexically_normal(); // the throwing overload fails on Windows for some paths
    if (ec) abs = path.lexically_normal();
    if (abs.filename().empty() && abs != abs.root_path()) abs = abs.parent_path(); // "/a/b/" -> "/a/b"
    return abs;
}

std::string trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return std::string(s);
}

// Match PlatformIO / configparser inline_comment_prefixes=(';', '#'): strip from the first `;` or `#` at index 0 or
// preceded by ASCII whitespace so URL fragments such as `repo.git#main` stay intact.
std::string_view strip_comment(std::string_view s) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        if ((s[i] == ';' || s[i] == '#') && (i == 0 || std::isspace(static_cast<unsigned char>(s[i - 1])))) {
            return s.substr(0, i);
        }
    }
    return s;
}

std::vector<std::string> split_list(std::string_view text) {
    std::vector<std::string> out;
    std::istringstream words{std::string(text)};
    for (std::string part; std::getline(words, part, ',');) {
        for (std::istringstream ws(part); ws >> part;) out.push_back(std::move(part));
    }
    return out;
}

std::optional<std::string> resolve_field(const std::map<std::string, std::map<std::string, std::string>>& settings,
                                         const std::string& section, const std::string& key,
                                         std::set<std::string>& visited) {
    if (!visited.insert(section).second) return std::nullopt;
    const auto s = settings.find(section);
    if (s == settings.end()) return std::nullopt;
    if (const auto it = s->second.find(key); it != s->second.end() && !it->second.empty()) {
        return it->second;
    }
    if (const auto ext = s->second.find("extends"); ext != s->second.end()) {
        for (const auto& parent : split_list(ext->second)) {
            if (auto val = resolve_field(settings, parent, key, visited)) return val;
        }
    }
    return std::nullopt;
}

} // namespace

std::optional<fs::path> find_pio(const fs::path& home) {
    if (auto found = os::find_in_path("pio")) return found;
    const auto bin = os::exe_name("pio");
    for (const auto& core : os::platformio_core_dirs(home)) {
        const fs::path candidate = os::venv_bin(core / "penv") / bin;
        if (std::error_code ec; fs::exists(candidate, ec)) return candidate;
    }
    if constexpr (os::kind() != os::Kind::Windows) {
        if (!home.empty()) {
            const fs::path local = home / ".local/bin" / bin;
            if (std::error_code ec; fs::exists(local, ec)) return local;
        }
    }
    return std::nullopt;
}

std::optional<ProjectInfo> read_project(const fs::path& given, std::string& why) {
    if (given.empty()) { // a project that is only being made (a GitHub clone under way) has no folder yet;
        why = "the project folder is not ready yet"; // absolute("") throws on Windows ("syntax is incorrect")
        return std::nullopt;
    }
    const fs::path dir = absolute_path(given);
    std::ifstream in(dir / "platformio.ini");
    if (!in) {
        why = "no platformio.ini in " + os::to_utf8(dir);
        return std::nullopt;
    }
    ProjectInfo info{dir, {}, {}, {}, {}, {}, {}};
    std::vector<std::string> default_envs;
    std::string section;
    std::string current_key;
    std::map<std::string, std::map<std::string, std::string>> settings; // section -> key -> value
    for (std::string raw; std::getline(in, raw);) {
        const bool indented = !raw.empty() && std::isspace(static_cast<unsigned char>(raw.front()));
        const auto line = trim(strip_comment(raw));
        if (line.empty()) continue;
        if (line.starts_with("[")) {
            const auto close = line.find(']');
            if (close == std::string::npos) continue;
            section = trim(line.substr(1, close - 1));
            current_key.clear();
            if (section.starts_with("env:")) {
                const auto env_name = trim(section.substr(4));
                if (!env_name.empty() && std::ranges::find(info.envs, env_name) == info.envs.end()) {
                    info.envs.push_back(env_name);
                }
            }
        } else if (indented && !current_key.empty()) {
            if (section == "platformio" && current_key == "default_envs") {
                for (auto& name : split_list(line)) default_envs.push_back(std::move(name));
            } else {
                auto& existing = settings[section][current_key];
                if (existing.empty()) existing = line;
                else existing += "\n" + line;
            }
        } else if (const auto eq = line.find('='); eq != std::string::npos && !indented) {
            current_key = trim(line.substr(0, eq));
            const auto val = trim(line.substr(eq + 1));
            settings[section][current_key] = val;
            if (section == "platformio" && current_key == "default_envs") {
                for (auto& name : split_list(val)) default_envs.push_back(std::move(name));
            }
        } else {
            current_key.clear();
        }
    }
    for (const auto& env : info.envs) {
        const std::array<std::pair<const char*, std::map<std::string, std::string>*>, 4> fields{{
            {"platform", &info.platforms},
            {"framework", &info.frameworks},
            {"board", &info.boards},
            {"board_build.mcu", &info.mcus},
        }};
        for (const auto& [key, target] : fields) {
            std::set<std::string> visited;
            auto val = resolve_field(settings, "env:" + env, key, visited);
            if (!val) val = resolve_field(settings, "env", key, visited);
            if (val) (*target)[env] = std::move(*val);
        }
    }
    if (info.envs.empty()) {
        why = "platformio.ini in " + os::to_utf8(dir) + " has no [env:...] section";
        return std::nullopt;
    }
    info.default_env = info.envs.front();
    for (const auto& name : default_envs) {
        if (std::ranges::find(info.envs, name) != info.envs.end()) {
            info.default_env = name;
            break;
        }
    }
    return info;
}

Invocation plain_flash(const fs::path& pio, const ProjectInfo& project, const std::string& env, const std::string& port) {
    return {{os::to_utf8(pio), "run", "-d", os::to_utf8(project.dir), "-e", env, "-t", "upload", "--upload-port", port}, {}};
}

} // namespace malgrind::host
