#pragma once

#include <tc4/pluginsdk/payloads.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tc4::sample::iphone {

inline constexpr std::size_t kMaxDeviceNameBytes = 255;
inline constexpr std::size_t kMaxUdidBytes = 128;

// Raw device entry discovered from `idevice_id` and `ideviceinfo`.
struct DeviceDescriptor {
    std::string udid;
    std::string rawName;

    friend bool operator==(const DeviceDescriptor &, const DeviceDescriptor &) = default;
};

// Sanitized, disambiguated device row shown at the plugin root (`/`).
struct ResolvedDevice {
    std::string displayName;
    std::string udid;

    friend bool operator==(const ResolvedDevice &, const ResolvedDevice &) = default;
};

// One item inside a device's AFC filesystem, independent of transport.
struct DeviceItem {
    std::string name;
    bool isFolder = false;
    std::optional<std::int64_t> size = std::nullopt;
    std::optional<double> modifiedUnixSeconds = std::nullopt;

    friend bool operator==(const DeviceItem &, const DeviceItem &) = default;
};

// Result of splitting a virtual plugin path into device + inner AFC path.
struct ParsedPath {
    bool isRoot = true;
    std::string deviceName;
    std::string innerPath;

    friend bool operator==(const ParsedPath &, const ParsedPath &) = default;
};

// Pure path validation and splitting for `/<Device>/<inner/path>`.
struct DevicePath {
    // Rejects NUL, ASCII control characters, and `.` / `..` path segments.
    [[nodiscard]] static bool isSafe(std::string_view path) noexcept;

    // Splits a safe virtual path into (isRoot, deviceName, innerPath).
    // Returns std::nullopt if `!isSafe(path)`.
    [[nodiscard]] static std::optional<ParsedPath> split(std::string_view path);

    // Splits `DCIM/100APPLE/IMG_0001.HEIC` -> (`DCIM/100APPLE`, `IMG_0001.HEIC`).
    [[nodiscard]] static std::pair<std::string, std::string>
    parentAndLeaf(std::string_view innerPath);

    // Converts an inner path (`""` or `"DCIM/x"`) into an absolute AFC path (`"/"` or `"/DCIM/x"`).
    [[nodiscard]] static std::string toRemoteAfcPath(std::string_view innerPath);
};

// Pure virtual tree mapping for connected devices and wire entries.
struct DeviceTree {
    // Strict allowlist for Apple UDIDs passed to `-u <udid>`: `[A-Za-z0-9][A-Za-z0-9_-]{0,127}`.
    [[nodiscard]] static bool isValidUdid(std::string_view udid) noexcept;

    // Sanitizes device names, disambiguates duplicates with UDID suffix, and sorts deterministically.
    [[nodiscard]] static std::vector<ResolvedDevice>
    resolveDevices(const std::vector<DeviceDescriptor> &rawDevices);

    // Maps a pure DeviceItem to a wire Entry (omitting size on directories).
    [[nodiscard]] static tc4::pluginsdk::Entry toWireEntry(const DeviceItem &item);
};

} // namespace tc4::sample::iphone
