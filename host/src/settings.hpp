#pragma once

// What the user may change before a run. Empty or zero means "what malgrind detected". The same record is stored with the run
// (what it was made with) and with the project (what to offer next time). See plan.hpp for how it becomes commands.

#include <nlohmann/json_fwd.hpp>

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace malgrind::host {

inline constexpr unsigned kDefaultRateHz = 997; // prime: no aliasing with the RTOS tick (matches the target agent default)
inline constexpr unsigned kMinRateHz = 10, kMaxRateHz = 5000;
inline constexpr std::array<unsigned, 11> kSupportedBauds{
    9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1000000, 1500000, 2000000,
};

struct RunSettings {
    std::string env{};          // PlatformIO environment; empty: the project's
    std::string extra_args{};   // words appended to both pio commands, split like a command line (no shell)
    std::string build_flags{};  // PLATFORMIO_BUILD_FLAGS: -D... flags PlatformIO adds to the project's own
    unsigned rate_hz = 0;       // samples per second per core; 0: the agent's default, kDefaultRateHz
    bool check_memory = false;  // opt-in memory error/leak hooks (slower, uses extra RAM)
    std::filesystem::path elf{}; // firmware ELF for function names; empty: found automatically
    std::string build_command{}, upload_command{}; // replace the detected command line (the agent's environment variables stay)
    std::string target_cfg{};   // OpenOCD target/board config for debug probe runs (e.g. "target/<chip>.cfg")
    std::string telemetry_transport{}; // target telemetry transport id; empty: family default
    unsigned telemetry_baud = 0;       // telemetry serial baud rate; 0: family default
    int telemetry_tx_pin = -1;         // telemetry TX GPIO pin; -1: chip/board default
    int telemetry_rx_pin = -1;         // telemetry RX GPIO pin; -1: chip/board default
    std::string telemetry_device{};    // host serial device ref for telemetry; empty: same as flash device

    bool operator==(const RunSettings&) const = default;
};

[[nodiscard]] bool is_supported_baud(unsigned baud) noexcept;

// Validates and normalizes a telemetry transport identifier (empty stays empty). Lowercases ASCII and allows [a-z0-9_-].
[[nodiscard]] std::optional<std::string> sanitize_telemetry_transport(std::string_view raw, std::string& error);

// Validates and trims an OpenOCD target config path (empty stays empty). Rejects control characters (including \x1a),
// blank whitespace-only values, and leading '-'.
[[nodiscard]] std::optional<std::string> sanitize_target_cfg(std::string_view raw, std::string& error);

void to_json(nlohmann::json& j, const RunSettings& s);
void from_json(const nlohmann::json& j, RunSettings& s); // tolerant: missing keys keep their defaults

} // namespace malgrind::host
