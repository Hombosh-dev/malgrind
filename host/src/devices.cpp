#include "devices.hpp"

#include "families/family.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <unordered_map>
#include <utility>

namespace malgrind::host {

namespace {

constexpr std::size_t kMaxDeviceIdLen = 96;

std::string sanitize_id(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() < kMaxDeviceIdLen ? raw.size() : kMaxDeviceIdLen);
    for (unsigned char ch : raw) {
        if (out.size() >= kMaxDeviceIdLen) break;
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '-') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('-');
        }
    }
    return out;
}

std::string append_id_suffix(std::string_view base, std::string_view raw_suffix) {
    const std::string suffix = sanitize_id(raw_suffix);
    if (suffix.empty()) return std::string(base);
    if (suffix.size() >= kMaxDeviceIdLen) return suffix.substr(0, kMaxDeviceIdLen);
    const std::size_t max_base = kMaxDeviceIdLen - suffix.size();
    std::string out(base.substr(0, std::min(base.size(), max_base)));
    out += suffix;
    return out;
}

template <typename Pred>
std::optional<std::optional<Device>> match_unique(const std::vector<Device>& now, Pred&& pred) {
    const Device* found = nullptr;
    for (const auto& d : now) {
        if (!pred(d)) continue;
        if (found != nullptr) return std::optional<Device>{std::nullopt};
        found = &d;
    }
    if (found != nullptr) return std::optional<Device>{*found};
    return std::nullopt;
}

} // namespace

std::string device_id(const os::PortInfo& port) {
    if (port.usb && !port.usb->serial.empty()) {
        return sanitize_id("usb-" + port.usb->vid + "-" + port.usb->pid + "-sn-" + port.usb->serial);
    }
    if (port.usb && !port.usb->location.empty()) {
        return sanitize_id("usb-" + port.usb->vid + "-" + port.usb->pid + "-at-" + port.usb->location);
    }
    return sanitize_id("port-" + (port.name.empty() ? port.path : port.name));
}

std::string probe_device_id(const DebugProbe& probe) {
    if (!probe.serial.empty()) {
        return sanitize_id("probe-" + probe.vid + "-" + probe.pid + "-sn-" + probe.serial);
    }
    if (!probe.location.empty()) {
        return sanitize_id("probe-" + probe.vid + "-" + probe.pid + "-at-" + probe.location);
    }
    return sanitize_id("probe-" + probe.vid + "-" + probe.pid + "-" + probe.name);
}

std::string family_hint_for_usb(std::string_view vid, std::string_view pid) {
    for (const Family* f : all_families()) {
        if (auto hint = f->family_hint_for_usb(vid, pid); !hint.empty()) return hint;
    }
    return {};
}

Device device_from_port(os::PortInfo port) {
    Device d;
    d.id = device_id(port);
    d.kind = DeviceKind::Serial;
    d.path = std::move(port.path);
    d.name = std::move(port.name);
    d.title = port.usb ? adapter_name(*port.usb) : (!port.description.empty() ? port.description : d.name);
    if (port.usb) d.family_hint = family_hint_for_usb(port.usb->vid, port.usb->pid);
    d.usb = std::move(port.usb);
    d.access = os::port_access(d.path);
    return d;
}

void disambiguate_device_ids(std::vector<Device>& devices) {
    auto count_ids = [&] {
        std::unordered_map<std::string, std::size_t> counts;
        counts.reserve(devices.size());
        for (const auto& d : devices) ++counts[d.id];
        return counts;
    };

    // Pass 1: append "-at-<location>" for colliding entries that have a USB location not already encoded.
    {
        const auto counts = count_ids();
        bool any_dup = false;
        for (const auto& [_, c] : counts) {
            if (c > 1) {
                any_dup = true;
                break;
            }
        }
        if (!any_dup) return;

        for (auto& d : devices) {
            if (counts.at(d.id) <= 1) continue;
            if (!d.usb || d.usb->location.empty()) continue;
            const std::string loc_suffix = "-at-" + sanitize_id(d.usb->location);
            if (!d.id.ends_with(loc_suffix)) {
                d.id = append_id_suffix(d.id, loc_suffix);
            }
        }
    }

    // Pass 2: append "-<name>" (or path) for remaining collisions when it differentiates entries in the group.
    {
        const auto counts = count_ids();
        std::unordered_map<std::string, std::vector<std::size_t>> dup_groups;
        for (std::size_t i = 0; i < devices.size(); ++i) {
            if (counts.at(devices[i].id) > 1) dup_groups[devices[i].id].push_back(i);
        }
        for (const auto& [_, indices] : dup_groups) {
            std::set<std::string> labels;
            for (const std::size_t idx : indices) {
                const auto& d = devices[idx];
                const std::string& raw = !d.name.empty() ? d.name : d.path;
                labels.insert(sanitize_id(raw));
            }
            if (labels.size() <= 1) continue; // all share the same label; numeric fallback is cleaner
            for (const std::size_t idx : indices) {
                auto& d = devices[idx];
                const std::string& raw = !d.name.empty() ? d.name : d.path;
                if (!raw.empty()) d.id = append_id_suffix(d.id, "-" + raw);
            }
        }
    }

    // Pass 3: deterministic numeric suffix "-<n>" guarantees strict uniqueness across all devices.
    {
        const auto counts = count_ids();
        std::set<std::string> used;
        for (const auto& d : devices) {
            if (counts.at(d.id) == 1) used.insert(d.id);
        }
        std::unordered_map<std::string, std::size_t> next_n;
        for (auto& d : devices) {
            if (counts.at(d.id) <= 1) continue;
            const std::string base = d.id;
            std::size_t& n = next_n[base];
            std::string candidate;
            do {
                ++n;
                candidate = append_id_suffix(base, "-" + std::to_string(n));
            } while (!used.insert(candidate).second);
            d.id = std::move(candidate);
        }
    }
}

std::vector<Device> list_devices() {
    std::vector<Device> out;
    for (auto& p : os::list_serial_ports()) {
        out.push_back(device_from_port(std::move(p)));
    }
    for (auto& probe : find_probes()) {
        Device d;
        d.id = probe_device_id(probe);
        d.kind = DeviceKind::Probe;
        d.path = "";
        d.name = probe.name;
        d.title = probe.name;
        d.family_hint = family_hint_for_usb(probe.vid, probe.pid);
        d.usb = os::UsbInfo{
            .vid = std::move(probe.vid),
            .pid = std::move(probe.pid),
            .product = std::move(probe.product),
            .manufacturer = std::move(probe.manufacturer),
            .serial = std::move(probe.serial),
            .location = std::move(probe.location),
        };
        d.access = {};
        out.push_back(std::move(d));
    }
    disambiguate_device_ids(out);
    return out;
}

std::optional<Device> resolve_device(std::string_view ref, const std::vector<Device>& now) {
    if (ref.empty()) return std::nullopt;
    if (auto res = match_unique(now, [&](const Device& d) { return d.id == ref; })) return *res;
    if (auto res = match_unique(now, [&](const Device& d) { return !d.path.empty() && d.path == ref; })) return *res;
    if (auto res = match_unique(now, [&](const Device& d) { return !d.name.empty() && d.name == ref; })) return *res;
    return std::nullopt;
}

} // namespace malgrind::host
