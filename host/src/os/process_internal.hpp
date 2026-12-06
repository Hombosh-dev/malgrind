#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace malgrind::host::os::detail {

// Emits complete non-empty lines separated by \r or \n, or flushes trailing buffered text when `all` is true.
void flush_lines(std::string& pending, const std::function<void(std::string_view)>& on_line, bool all);

// Pure Windows PATHEXT candidate generator: rejects .bat/.cmd, keeps exact name if its extension is in PATHEXT,
// and appends non-batch PATHEXT extensions for extensionless or dotted names like "python3.12".
[[nodiscard]] std::vector<std::string> windows_pathext_candidates(std::string_view name, std::string_view pathext);

// Pure Windows environment block sorter: keeps "=C:" drive entries first, sorts keys case-insensitively (uppercase).
void sort_windows_env_entries(std::vector<std::wstring>& entries);

} // namespace malgrind::host::os::detail
