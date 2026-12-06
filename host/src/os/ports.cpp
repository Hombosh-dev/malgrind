#include "os/ports.hpp"
#include "os/paths.hpp"

#include <cctype>
#include <cstddef>

namespace malgrind::host::os {

namespace {

bool is_word_char(char c) {
    const auto uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) != 0 || c == '_';
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool istarts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
}

std::optional<std::string> find_hex4_tag(std::string_view s, std::string_view prefix) {
    for (std::size_t i = 0; i + prefix.size() + 4 <= s.size(); ++i) {
        if (i > 0 && is_word_char(s[i - 1])) continue;
        if (!iequals(s.substr(i, prefix.size()), prefix)) continue;

        const std::size_t hex_start = i + prefix.size();
        if (hex_start + 4 < s.size() && is_word_char(s[hex_start + 4])) continue;

        std::string out;
        out.reserve(4);
        bool ok = true;
        for (std::size_t j = 0; j < 4; ++j) {
            const auto ch = static_cast<unsigned char>(s[hex_start + j]);
            if (std::isxdigit(ch) == 0) {
                ok = false;
                break;
            }
            out.push_back(static_cast<char>(std::tolower(ch)));
        }
        if (ok) return out;
    }
    return std::nullopt;
}

std::vector<std::string_view> split_sv(std::string_view s, char delim) {
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    for (;;) {
        const std::size_t next = s.find(delim, pos);
        if (next == std::string_view::npos) {
            parts.push_back(s.substr(pos));
            break;
        }
        parts.push_back(s.substr(pos, next - pos));
        pos = next + 1;
    }
    return parts;
}

} // namespace

std::string_view serial_search_hint() noexcept {
    switch (kind()) {
        case Kind::Linux: return "/dev/ttyUSB*, /dev/ttyACM*";
        case Kind::MacOS: return "/dev/cu.usb*";
        case Kind::Windows: return "COM ports of USB devices";
    }
    return {};
}

std::optional<VidPid> parse_vid_pid(std::string_view hardware_id) {
    auto vid = find_hex4_tag(hardware_id, "vid_");
    if (!vid) return std::nullopt;
    auto pid = find_hex4_tag(hardware_id, "pid_");
    if (!pid) return std::nullopt;
    return VidPid{std::move(*vid), std::move(*pid)};
}

std::string parse_windows_serial(std::string_view instance_id) {
    // Windows device instance IDs have the form "<enumerator>\<device-id>\<instance-id>".
    const auto parts = split_sv(instance_id, '\\');
    if (parts.size() != 3 || parts[0].empty() || parts[1].empty() || parts[2].empty()) return {};

    if (iequals(parts[0], "FTDIBUS")) {
        // FTDI serial ports encode the adapter serial in the middle segment: "VID_xxxx+PID_yyyy+<serial>".
        const auto fields = split_sv(parts[1], '+');
        if (fields.size() != 3) return {};
        if (!istarts_with(fields[0], "VID_") || fields[0].size() <= 4) return {};
        if (!istarts_with(fields[1], "PID_") || fields[1].size() <= 4) return {};
        const std::string_view serial = fields[2];
        if (serial.empty() || serial.find('&') != std::string_view::npos) return {};
        return std::string(serial);
    }

    const std::string_view serial = parts[2];
    // Windows synthesizes instance IDs containing '&' when the device has no USB serial descriptor.
    if (serial.find('&') != std::string_view::npos) return {};
    return std::string(serial);
}

bool natural_port_less(std::string_view a, std::string_view b) noexcept {
    auto is_digit = [](char c) noexcept { return c >= '0' && c <= '9'; };
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < a.size() && j < b.size()) {
        if (is_digit(a[i]) && is_digit(b[j])) {
            const std::size_t ia_start = i;
            while (i < a.size() && is_digit(a[i])) ++i;
            const std::size_t jb_start = j;
            while (j < b.size() && is_digit(b[j])) ++j;

            std::size_t ia0 = ia_start;
            while (ia0 < i && a[ia0] == '0') ++ia0;
            std::size_t jb0 = jb_start;
            while (jb0 < j && b[jb0] == '0') ++jb0;

            const std::size_t len_a = i - ia0;
            const std::size_t len_b = j - jb0;
            if (len_a != len_b) return len_a < len_b;
            const int cmp = a.substr(ia0, len_a).compare(b.substr(jb0, len_b));
            if (cmp != 0) return cmp < 0;
        } else {
            if (a[i] != b[j]) {
                return static_cast<unsigned char>(a[i]) < static_cast<unsigned char>(b[j]);
            }
            ++i;
            ++j;
        }
    }
    if (i != a.size() || j != b.size()) {
        return i == a.size();
    }
    return a < b;
}

bool is_composite_usb_interface(std::string_view instance_or_hw_id) noexcept {
    constexpr std::string_view kMarker = "&mi_";
    if (instance_or_hw_id.size() < kMarker.size()) return false;
    for (std::size_t i = 0; i + kMarker.size() <= instance_or_hw_id.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < kMarker.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(instance_or_hw_id[i + j])) != kMarker[j]) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

std::string normalize_windows_com_path(std::string_view path) {
    if (path.size() < 4 || path.starts_with("\\\\")) return std::string(path);
    std::string_view core = path;
    if (core.back() == ':') core.remove_suffix(1);
    if (core.size() < 4) return std::string(path);
    const auto c0 = static_cast<char>(std::tolower(static_cast<unsigned char>(core[0])));
    const auto c1 = static_cast<char>(std::tolower(static_cast<unsigned char>(core[1])));
    const auto c2 = static_cast<char>(std::tolower(static_cast<unsigned char>(core[2])));
    if (c0 != 'c' || c1 != 'o' || c2 != 'm') return std::string(path);
    for (std::size_t i = 3; i < core.size(); ++i) {
        if (core[i] < '0' || core[i] > '9') return std::string(path);
    }
    return "\\\\.\\" + std::string(core);
}

} // namespace malgrind::host::os
