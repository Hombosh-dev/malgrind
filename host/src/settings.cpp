#include "settings.hpp"

#include "os/paths.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>

namespace malgrind::host {

namespace {

bool has_control_char(std::string_view s) {
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f) return true;
    }
    return false;
}

std::string trim_spaces(std::string_view s) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return std::string(s);
}

} // namespace

bool is_supported_baud(unsigned baud) noexcept {
    return std::ranges::find(kSupportedBauds, baud) != kSupportedBauds.end();
}

std::optional<std::string> sanitize_telemetry_transport(std::string_view raw, std::string& error) {
    error.clear();
    if (raw.empty()) return std::string{};
    if (has_control_char(raw)) {
        error = "invalid telemetry transport: control characters are not allowed";
        return std::nullopt;
    }
    std::string trimmed = trim_spaces(raw);
    if (trimmed.empty()) {
        error = "invalid telemetry transport: must not be blank";
        return std::nullopt;
    }
    if (trimmed.front() == '-') {
        error = "invalid telemetry transport: must not start with '-'";
        return std::nullopt;
    }
    for (char& c : trimmed) {
        const unsigned char uc = static_cast<unsigned char>(c);
        c = static_cast<char>(std::tolower(uc));
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') {
            error = "invalid telemetry transport: only letters, digits, '_' and '-' are allowed";
            return std::nullopt;
        }
    }
    return trimmed;
}

std::optional<std::string> sanitize_target_cfg(std::string_view raw, std::string& error) {
    error.clear();
    if (raw.empty()) return std::string{};
    if (has_control_char(raw)) {
        error = "invalid target config path: control characters are not allowed";
        return std::nullopt;
    }
    std::string trimmed = trim_spaces(raw);
    if (trimmed.empty()) {
        error = "invalid target config path: must not be blank";
        return std::nullopt;
    }
    if (trimmed.front() == '-') {
        error = "invalid target config path: must not start with '-'";
        return std::nullopt;
    }
    if (trimmed.front() == '/' || trimmed.front() == '\\' ||
        (trimmed.size() >= 2 && std::isalpha(static_cast<unsigned char>(trimmed[0])) && trimmed[1] == ':')) {
        error = "invalid target config path: must be a relative path";
        return std::nullopt;
    }
    std::size_t pos = 0;
    while (pos <= trimmed.size()) {
        const auto sep = trimmed.find_first_of("/\\", pos);
        const std::string_view seg =
            sep == std::string::npos ? std::string_view(trimmed).substr(pos) : std::string_view(trimmed).substr(pos, sep - pos);
        if (seg == "..") {
            error = "invalid target config path: '..' path segments are not allowed";
            return std::nullopt;
        }
        if (sep == std::string::npos) break;
        pos = sep + 1;
    }
    return trimmed;
}

void to_json(nlohmann::json& j, const RunSettings& s) {
    j = {{"env", s.env},
         {"extra_args", s.extra_args},
         {"build_flags", s.build_flags},
         {"rate_hz", s.rate_hz},
         {"check_memory", s.check_memory},
         {"elf", os::to_utf8(s.elf)},
         {"build_command", s.build_command},
         {"upload_command", s.upload_command},
         {"target_cfg", s.target_cfg},
         {"telemetry_transport", s.telemetry_transport},
         {"telemetry_baud", s.telemetry_baud},
         {"telemetry_tx_pin", s.telemetry_tx_pin},
         {"telemetry_rx_pin", s.telemetry_rx_pin},
         {"telemetry_device", s.telemetry_device}};
}

void from_json(const nlohmann::json& j, RunSettings& s) {
    s = {};
    if (!j.is_object()) return;
    auto text = [&](const char* key) { return j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string{}; };
    s.env = text("env");
    s.extra_args = text("extra_args");
    s.build_flags = text("build_flags");
    s.elf = os::from_utf8(text("elf"));
    s.build_command = text("build_command");
    s.upload_command = text("upload_command");
    s.target_cfg = text("target_cfg");
    s.telemetry_transport = text("telemetry_transport");
    s.telemetry_device = text("telemetry_device");
    if (j.contains("rate_hz") && j["rate_hz"].is_number_unsigned()) s.rate_hz = j["rate_hz"].get<unsigned>();
    if (j.contains("check_memory") && j["check_memory"].is_boolean()) s.check_memory = j["check_memory"].get<bool>();
    if (j.contains("telemetry_baud") && j["telemetry_baud"].is_number_unsigned())
        s.telemetry_baud = j["telemetry_baud"].get<unsigned>();
    if (j.contains("telemetry_tx_pin") && j["telemetry_tx_pin"].is_number_integer())
        s.telemetry_tx_pin = j["telemetry_tx_pin"].get<int>();
    if (j.contains("telemetry_rx_pin") && j["telemetry_rx_pin"].is_number_integer())
        s.telemetry_rx_pin = j["telemetry_rx_pin"].get<int>();
}

} // namespace malgrind::host
