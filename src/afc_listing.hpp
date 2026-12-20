#pragma once

#include "device_tree.hpp"

#include <tc4/pluginsdk/wire.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace tc4::sample::iphone {

// Outcome of one OS subprocess invocation.
struct ProcessResult {
    int exitCode = -1;
    bool signaled = false;
    int termSignal = 0;
    bool timedOut = false;
    bool cancelled = false;
    bool toolNotFound = false;
    bool truncated = false;
    std::string stdoutBytes = {};
    std::string stderrBytes = {};

    friend bool operator==(const ProcessResult &, const ProcessResult &) = default;
};

// Classified AFC / libimobiledevice error ready to turn into tc4::pluginsdk::PluginError.
struct AfcError {
    tc4::pluginsdk::ErrorKind kind = tc4::pluginsdk::ErrorKind::Failed;
    std::string message;

    friend bool operator==(const AfcError &, const AfcError &) = default;
};

// Pure parser and error classifier for libimobiledevice 1.4.0 CLI output.
struct AFCListing {
    // Removes ANSI CSI escape sequences (e.g., `\x1b[36m`, `\x1b[0m`).
    [[nodiscard]] static std::string stripAnsiEscapes(std::string_view text);

    // Parses one `afcclient ls -l` output line into a DeviceItem.
    // Drops `.`, `..`, `total ...`, `Error: ...`, `[disconnected]`, symlinks (`l...`),
    // zeroed failed-stat rows (`nlink == 0`), and names with `/` or control characters.
    [[nodiscard]] static std::optional<DeviceItem> parseListingLine(std::string_view line);

    // Parses `afcclient info <path>` JSON output for `leafName`.
    // Rejects `S_IFLNK` and malformed/missing `st_ifmt` payloads.
    [[nodiscard]] static std::optional<DeviceItem> parseInfoJson(std::string_view jsonText,
                                                                 std::string_view leafName);

    // Classifies subprocess failure, missing tools, usbmuxd/lockdown errors,
    // mid-operation `[disconnected]` / `WIFSIGNALED`, and silent exit-0 `Error: ` stdout lines.
    [[nodiscard]] static std::optional<AfcError> classifyError(std::string_view toolName,
                                                               const ProcessResult &result);

    // Actionable message when a required libimobiledevice tool is missing from PATH.
    [[nodiscard]] static std::string missingToolMessage(std::string_view toolName);
};

} // namespace tc4::sample::iphone
