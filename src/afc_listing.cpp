#include "afc_listing.hpp"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace tc4::sample::iphone {
namespace {

bool isAsciiControl(unsigned char ch) noexcept {
    return ch < 0x20U || ch == 0x7FU;
}

std::string_view trimView(std::string_view text) noexcept {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return text;
}

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    const auto it = std::search(haystack.begin(),
                                haystack.end(),
                                needle.begin(),
                                needle.end(),
                                [](char lhs, char rhs) {
                                    return std::tolower(static_cast<unsigned char>(lhs)) ==
                                           std::tolower(static_cast<unsigned char>(rhs));
                                });
    return it != haystack.end();
}

std::optional<std::int64_t> parseSignedInt64(std::string_view text) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    std::int64_t value = 0;
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    return value;
}

std::optional<int> parseMonthAbbrev(std::string_view mon) noexcept {
    static constexpr std::array<std::string_view, 12> kMonths = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    for (std::size_t index = 0; index < kMonths.size(); ++index) {
        if (kMonths[index] == mon) {
            return static_cast<int>(index + 1);
        }
    }
    return std::nullopt;
}

// Howard Hinnant's civil-to-days algorithm (UTC, zero locale/DST dependency).
std::int64_t daysFromCivil(std::int64_t year, unsigned month, unsigned day) noexcept {
    year -= (month <= 2U) ? 1 : 0;
    const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    const auto yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy = (153U * (month + (month > 2U ? static_cast<unsigned>(-3) : 9U)) + 2U) / 5U +
                         day - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

std::optional<double> parseUtcTimestamp(std::string_view dayText,
                                        std::string_view monText,
                                        std::string_view yearText,
                                        std::string_view timeText) noexcept {
    const auto day = parseSignedInt64(dayText);
    const auto month = parseMonthAbbrev(monText);
    const auto year = parseSignedInt64(yearText);
    if (!day || !month || !year || *day < 1 || *day > 31 || *year < 1970 || *year > 9999) {
        return std::nullopt;
    }
    if (timeText.size() != 8 || timeText[2] != ':' || timeText[5] != ':') {
        return std::nullopt;
    }
    const auto hour = parseSignedInt64(timeText.substr(0, 2));
    const auto minute = parseSignedInt64(timeText.substr(3, 2));
    const auto second = parseSignedInt64(timeText.substr(6, 2));
    if (!hour || !minute || !second || *hour < 0 || *hour > 23 || *minute < 0 || *minute > 59 ||
        *second < 0 || *second > 60) {
        return std::nullopt;
    }
    const std::int64_t days =
        daysFromCivil(*year, static_cast<unsigned>(*month), static_cast<unsigned>(*day));
    const std::int64_t totalSeconds =
        days * 86400 + (*hour) * 3600 + (*minute) * 60 + std::min<std::int64_t>(*second, 59);
    return static_cast<double>(totalSeconds);
}

std::optional<std::int64_t> parseJsonInt64(const QJsonValue &value) {
    if (value.isString()) {
        const std::string text = value.toString().toStdString();
        return parseSignedInt64(trimView(text));
    }
    if (value.isDouble()) {
        const double raw = value.toDouble();
        if (!std::isfinite(raw) || raw < 0.0 ||
            raw >= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
            return std::nullopt;
        }
        return static_cast<std::int64_t>(raw);
    }
    return std::nullopt;
}

bool hasExactTrimmedLine(std::string_view text, std::string_view target) {
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::string_view rawLine =
            (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        if (trimView(rawLine) == target) {
            return true;
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return false;
}

std::optional<std::string> findStdoutErrorLine(std::string_view stdoutText) {
    std::size_t pos = 0;
    while (pos <= stdoutText.size()) {
        const std::size_t nl = stdoutText.find('\n', pos);
        const std::string_view rawLine = (nl == std::string_view::npos)
                                             ? stdoutText.substr(pos)
                                             : stdoutText.substr(pos, nl - pos);
        const std::string clean = AFCListing::stripAnsiEscapes(rawLine);
        const std::string_view trimmed = trimView(clean);
        if (trimmed.starts_with("Error: ")) {
            return std::string(trimmed);
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return std::nullopt;
}

AfcError classifyErrorText(std::string_view text, bool fromStderr) {
    const std::string trimmed(trimView(text));

    if (fromStderr && (containsCaseInsensitive(trimmed, "No device found") ||
                       containsCaseInsensitive(trimmed, "not found!"))) {
        return AfcError{.kind = tc4::pluginsdk::ErrorKind::NotFound,
                        .message = "The iPhone is no longer connected."};
    }

    if (containsCaseInsensitive(trimmed, "Object not found") ||
        containsCaseInsensitive(trimmed, "AFC_E_OBJECT_NOT_FOUND")) {
        return AfcError{.kind = tc4::pluginsdk::ErrorKind::NotFound, .message = trimmed};
    }

    if (containsCaseInsensitive(trimmed, "Permission denied") ||
        containsCaseInsensitive(trimmed, "AFC_E_PERM_DENIED")) {
        return AfcError{.kind = tc4::pluginsdk::ErrorKind::PermissionDenied, .message = trimmed};
    }

    if (containsCaseInsensitive(trimmed, "usbmuxd") ||
        containsCaseInsensitive(trimmed, "Unable to retrieve device list")) {
        return AfcError{
            .kind = tc4::pluginsdk::ErrorKind::Failed,
            .message =
                "Could not reach usbmuxd. Install libimobiledevice-utils and usbmuxd, and ensure "
                "the usbmuxd service is running (sudo systemctl enable --now usbmuxd)."};
    }

    if (containsCaseInsensitive(trimmed, "lockdownd") ||
        containsCaseInsensitive(trimmed, "Password protected") ||
        containsCaseInsensitive(trimmed, "Pairing dialog") ||
        containsCaseInsensitive(trimmed, "User denied") ||
        containsCaseInsensitive(trimmed, "Invalid HostID") ||
        containsCaseInsensitive(trimmed, "Trust")) {
        return AfcError{
            .kind = tc4::pluginsdk::ErrorKind::Failed,
            .message = "The iPhone is locked or not paired with this computer. Unlock it, tap "
                       "\"Trust This Computer\" (or run `idevicepair pair`), and try again."};
    }

    return AfcError{.kind = tc4::pluginsdk::ErrorKind::Failed, .message = trimmed};
}

} // namespace

std::string AFCListing::stripAnsiEscapes(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t index = 0;
    while (index < text.size()) {
        if (text[index] == '\x1b' && index + 1 < text.size() && text[index + 1] == '[') {
            index += 2;
            while (index < text.size() &&
                   !(text[index] >= '@' && text[index] <= '~')) {
                ++index;
            }
            if (index < text.size()) {
                ++index;
            }
            continue;
        }
        out.push_back(text[index]);
        ++index;
    }
    return out;
}

std::optional<DeviceItem> AFCListing::parseListingLine(std::string_view rawLine) {
    std::string line = stripAnsiEscapes(rawLine);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    if (line.empty()) {
        return std::nullopt;
    }
    const std::string_view trimmed = trimView(line);
    if (trimmed.empty() || trimmed.starts_with("total ") || trimmed.starts_with("Error: ") ||
        trimmed == "[disconnected]") {
        return std::nullopt;
    }

    // Parse first 9 whitespace-separated columns:
    // [0] mode, [1] links, [2] user, [3] group, [4] size,
    // [5] day, [6] month, [7] year, [8] HH:MM:SS, then one space + exact filename.
    std::array<std::string_view, 9> fields{};
    std::size_t pos = 0;
    const std::string_view view(line);
    for (std::size_t fieldIdx = 0; fieldIdx < fields.size(); ++fieldIdx) {
        while (pos < view.size() && view[pos] == ' ') {
            ++pos;
        }
        if (pos >= view.size()) {
            return std::nullopt;
        }
        const std::size_t start = pos;
        while (pos < view.size() && view[pos] != ' ') {
            ++pos;
        }
        fields[fieldIdx] = view.substr(start, pos - start);
    }

    if (pos >= view.size() || view[pos] != ' ') {
        return std::nullopt;
    }
    const std::string_view nameView = view.substr(pos + 1);
    if (nameView.empty() || nameView == "." || nameView == "..") {
        return std::nullopt;
    }
    for (const char ch : nameView) {
        if (ch == '/' || isAsciiControl(static_cast<unsigned char>(ch))) {
            return std::nullopt;
        }
    }

    const std::string_view mode = fields[0];
    if (mode.empty() || mode.front() == 'l') {
        // Skip symlinks cleanly (no symlink escape or dead-link confusion).
        return std::nullopt;
    }

    const auto links = parseSignedInt64(fields[1]);
    if (!links || *links <= 0) {
        // Guard against afcclient print_file_info zeroed rows on failed stat (nlink == 0).
        return std::nullopt;
    }

    const auto size = parseSignedInt64(fields[4]);
    if (!size || *size < 0) {
        return std::nullopt;
    }

    const bool isFolder = (mode.front() == 'd');
    const auto modified = parseUtcTimestamp(fields[5], fields[6], fields[7], fields[8]);

    return DeviceItem{
        .name = std::string(nameView),
        .isFolder = isFolder,
        .size = isFolder ? std::nullopt : std::optional<std::int64_t>(*size),
        .modifiedUnixSeconds = modified,
    };
}

std::optional<DeviceItem> AFCListing::parseInfoJson(std::string_view jsonText,
                                                    std::string_view leafName) {
    if (leafName.empty() || leafName == "." || leafName == "..") {
        return std::nullopt;
    }
    for (const char ch : leafName) {
        if (ch == '/' || isAsciiControl(static_cast<unsigned char>(ch))) {
            return std::nullopt;
        }
    }

    const QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray(jsonText.data(), static_cast<qsizetype>(jsonText.size())));
    if (!doc.isObject()) {
        return std::nullopt;
    }
    const QJsonObject obj = doc.object();
    const QJsonValue ifmtVal = obj.value(QStringLiteral("st_ifmt"));
    if (!ifmtVal.isString()) {
        return std::nullopt;
    }
    const std::string ifmt = ifmtVal.toString().toStdString();
    if (ifmt == "S_IFLNK") {
        return std::nullopt;
    }
    const bool isFolder = (ifmt == "S_IFDIR");

    std::optional<std::int64_t> size = std::nullopt;
    if (!isFolder) {
        size = parseJsonInt64(obj.value(QStringLiteral("st_size")));
    }

    std::optional<double> modified = std::nullopt;
    if (const auto mtimeNs = parseJsonInt64(obj.value(QStringLiteral("st_mtime")))) {
        if (*mtimeNs >= 0) {
            modified = static_cast<double>(*mtimeNs) / 1'000'000'000.0;
        }
    }

    return DeviceItem{
        .name = std::string(leafName),
        .isFolder = isFolder,
        .size = size,
        .modifiedUnixSeconds = modified,
    };
}

std::optional<AfcError> AFCListing::classifyError(std::string_view toolName,
                                                  const ProcessResult &result) {
    if (result.toolNotFound) {
        return AfcError{.kind = tc4::pluginsdk::ErrorKind::Failed,
                        .message = missingToolMessage(toolName)};
    }
    if (result.cancelled) {
        return AfcError{.kind = tc4::pluginsdk::ErrorKind::Cancelled, .message = {}};
    }
    if (result.timedOut) {
        return AfcError{.kind = tc4::pluginsdk::ErrorKind::Failed,
                        .message = std::string(toolName) +
                                   " timed out while communicating with the iPhone."};
    }

    // Whole trimmed line "[disconnected]" in stdout or stderr, or signal termination.
    if (result.signaled || hasExactTrimmedLine(result.stdoutBytes, "[disconnected]") ||
        hasExactTrimmedLine(result.stderrBytes, "[disconnected]")) {
        return AfcError{.kind = tc4::pluginsdk::ErrorKind::Failed,
                        .message = "The iPhone disconnected during the operation."};
    }

    // Check stderr-specific disconnect/device-absent diagnostics and non-zero exit.
    const std::string cleanStderr = stripAnsiEscapes(result.stderrBytes);
    const std::string_view trimmedStderr = trimView(cleanStderr);
    if (result.exitCode != 0) {
        if (!trimmedStderr.empty()) {
            return classifyErrorText(trimmedStderr, /*fromStderr=*/true);
        }
        if (const auto stdoutErr = findStdoutErrorLine(result.stdoutBytes)) {
            return classifyErrorText(*stdoutErr, /*fromStderr=*/false);
        }
        return AfcError{.kind = tc4::pluginsdk::ErrorKind::Failed,
                        .message = std::string(toolName) + " failed with exit code " +
                                   std::to_string(result.exitCode) + "."};
    }

    // afcclient 1.4.0 exits 0 even when subcommands (ls/info/get) print "Error: ..." to stdout.
    if (const auto stdoutErr = findStdoutErrorLine(result.stdoutBytes)) {
        return classifyErrorText(*stdoutErr, /*fromStderr=*/false);
    }

    return std::nullopt;
}

std::string AFCListing::missingToolMessage(std::string_view toolName) {
    return "Required tool '" + std::string(toolName) +
           "' was not found in PATH. Install libimobiledevice-utils and usbmuxd "
           "(Ubuntu 26.04: `sudo apt install libimobiledevice-utils usbmuxd`; "
           "Fedora 43: `sudo dnf install libimobiledevice-utils usbmuxd`).";
}

} // namespace tc4::sample::iphone
