#include "os/process.hpp"

#include "os/process_internal.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>

namespace malgrind::host::os {

namespace {

// Locale-independent UTF-8 -> wide conversion so windows_command_line() behaves identically on every OS.
std::wstring utf8_to_wstring(std::string_view s) {
    std::wstring out;
    out.reserve(s.size());
    auto append_cp = [&](std::uint32_t cp) {
        if constexpr (sizeof(wchar_t) == 2) {
            if (cp <= 0xFFFF) {
                out.push_back(static_cast<wchar_t>(cp));
            } else {
                cp -= 0x10000;
                out.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
                out.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
            }
        } else {
            out.push_back(static_cast<wchar_t>(cp));
        }
    };
    auto is_cont = [](unsigned char b) { return (b & 0xC0) == 0x80; };
    for (std::size_t i = 0; i < s.size();) {
        const auto b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80) {
            append_cp(b0);
            ++i;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < s.size() && is_cont(static_cast<unsigned char>(s[i + 1]))) {
            const std::uint32_t cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            if (cp >= 0x80) {
                append_cp(cp);
                i += 2;
            } else {
                append_cp(0xFFFD);
                ++i;
            }
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < s.size() && is_cont(static_cast<unsigned char>(s[i + 1])) &&
                   is_cont(static_cast<unsigned char>(s[i + 2]))) {
            const std::uint32_t cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                                     (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            if (cp >= 0x800 && (cp < 0xD800 || cp > 0xDFFF)) {
                append_cp(cp);
                i += 3;
            } else {
                append_cp(0xFFFD);
                ++i;
            }
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < s.size() && is_cont(static_cast<unsigned char>(s[i + 1])) &&
                   is_cont(static_cast<unsigned char>(s[i + 2])) && is_cont(static_cast<unsigned char>(s[i + 3]))) {
            const std::uint32_t cp = ((b0 & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                                     ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                                     (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            if (cp >= 0x10000 && cp <= 0x10FFFF) {
                append_cp(cp);
                i += 4;
            } else {
                append_cp(0xFFFD);
                ++i;
            }
        } else {
            append_cp(0xFFFD);
            ++i;
        }
    }
    return out;
}

} // namespace

std::wstring windows_command_line(const std::vector<std::string>& argv_utf8) {
    std::wstring cmd;
    for (std::size_t idx = 0; idx < argv_utf8.size(); ++idx) {
        if (idx > 0) cmd.push_back(L' ');
        const std::wstring arg = utf8_to_wstring(argv_utf8[idx]);
        if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
            cmd.append(arg);
            continue;
        }
        cmd.push_back(L'"');
        for (auto it = arg.begin(); it != arg.end();) {
            std::size_t backslashes = 0;
            while (it != arg.end() && *it == L'\\') {
                ++it;
                ++backslashes;
            }
            if (it == arg.end()) {
                // Closing quote follows: double trailing backslashes so they stay literal.
                cmd.append(backslashes * 2, L'\\');
                break;
            }
            if (*it == L'"') {
                cmd.append(backslashes * 2 + 1, L'\\');
                cmd.push_back(*it);
            } else {
                cmd.append(backslashes, L'\\');
                cmd.push_back(*it);
            }
            ++it;
        }
        cmd.push_back(L'"');
    }
    return cmd;
}

namespace detail {

void flush_lines(std::string& pending, const std::function<void(std::string_view)>& on_line, bool all) {
    for (std::size_t at; (at = pending.find_first_of("\r\n")) != std::string::npos;) {
        if (at > 0 && on_line) on_line(std::string_view(pending).substr(0, at));
        pending.erase(0, at + 1);
    }
    if (all && !pending.empty()) {
        if (on_line) on_line(pending);
        pending.clear();
    }
}

namespace {

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool is_batch_extension(std::string_view ext) noexcept {
    return ascii_iequals(ext, ".bat") || ascii_iequals(ext, ".cmd");
}

std::string_view file_extension(std::string_view path) noexcept {
    const std::size_t sep = path.find_last_of("/\\");
    const std::string_view base = sep == std::string_view::npos ? path : path.substr(sep + 1);
    const std::size_t dot = base.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return {};
    return base.substr(dot);
}

std::wstring_view windows_env_key(std::wstring_view entry) noexcept {
    const std::size_t start = (!entry.empty() && entry[0] == L'=') ? 1 : 0;
    const std::size_t eq = entry.find(L'=', start);
    return eq == std::wstring_view::npos ? entry : entry.substr(0, eq);
}

wchar_t ascii_upper_w(wchar_t c) noexcept {
    return (c >= L'a' && c <= L'z') ? static_cast<wchar_t>(c - L'a' + L'A') : c;
}

} // namespace

std::vector<std::string> windows_pathext_candidates(std::string_view name, std::string_view pathext) {
    if (name.empty()) return {};
    const std::string_view ext = file_extension(name);
    if (is_batch_extension(ext)) return {};

    const std::string_view effective = pathext.empty() ? std::string_view(".COM;.EXE") : pathext;
    std::vector<std::string> all_exts;
    std::vector<std::string> non_batch_exts;
    std::size_t pos = 0;
    while (pos <= effective.size()) {
        const std::size_t next = effective.find(';', pos);
        const std::string_view raw =
            next == std::string_view::npos ? effective.substr(pos) : effective.substr(pos, next - pos);
        if (!raw.empty()) {
            std::string normalized = raw.front() == '.' ? std::string(raw) : "." + std::string(raw);
            for (char& c : normalized) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            all_exts.push_back(normalized);
            if (!is_batch_extension(normalized)) {
                non_batch_exts.push_back(std::move(normalized));
            }
        }
        if (next == std::string_view::npos) break;
        pos = next + 1;
    }

    if (!ext.empty()) {
        for (const auto& known : all_exts) {
            if (ascii_iequals(ext, known)) {
                return {std::string(name)};
            }
        }
    }

    std::vector<std::string> out;
    out.reserve(non_batch_exts.size() + (ext.empty() ? 0 : 1));
    for (const auto& e : non_batch_exts) {
        out.push_back(std::string(name) + e);
    }
    if (!ext.empty()) {
        out.emplace_back(name);
    }
    return out;
}

void sort_windows_env_entries(std::vector<std::wstring>& entries) {
    std::ranges::sort(entries, [](const std::wstring& a, const std::wstring& b) {
        const bool a_special = !a.empty() && a[0] == L'=';
        const bool b_special = !b.empty() && b[0] == L'=';
        if (a_special != b_special) return a_special;

        const std::wstring_view ka = windows_env_key(a);
        const std::wstring_view kb = windows_env_key(b);
        const std::size_t n = std::min(ka.size(), kb.size());
        for (std::size_t i = 0; i < n; ++i) {
            const wchar_t ca = ascii_upper_w(ka[i]);
            const wchar_t cb = ascii_upper_w(kb[i]);
            if (ca != cb) return ca < cb;
        }
        if (ka.size() != kb.size()) return ka.size() < kb.size();
        return a < b;
    });
}

} // namespace detail

} // namespace malgrind::host::os
