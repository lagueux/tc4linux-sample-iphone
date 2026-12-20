#include "device_tree.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>

namespace tc4::sample::iphone {
namespace {

bool isAsciiControl(unsigned char ch) noexcept {
    return ch < 0x20U || ch == 0x7FU;
}

std::string asciiLower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        const auto uch = static_cast<unsigned char>(ch);
        out.push_back(static_cast<char>(std::tolower(uch)));
    }
    return out;
}

// Truncates UTF-8 string to at most `maxBytes` without splitting a multi-byte codepoint.
std::string truncateUtf8(std::string_view text, std::size_t maxBytes) {
    if (text.size() <= maxBytes) {
        return std::string(text);
    }
    std::size_t end = maxBytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
        --end;
    }
    return std::string(text.substr(0, end));
}

std::string sanitizeRawName(std::string_view rawName, std::string_view fallbackUdid) {
    std::string cleaned;
    cleaned.reserve(rawName.size());
    for (const char ch : rawName) {
        const auto uch = static_cast<unsigned char>(ch);
        if (isAsciiControl(uch)) {
            continue;
        }
        cleaned.push_back(ch == '/' ? '-' : ch);
    }

    const auto firstNonSpace = std::ranges::find_if_not(cleaned, [](char ch) {
        return std::isspace(static_cast<unsigned char>(ch)) != 0;
    });
    if (firstNonSpace == cleaned.end()) {
        return std::string(fallbackUdid);
    }
    const auto lastNonSpace =
        std::find_if_not(cleaned.rbegin(), cleaned.rend(), [](char ch) {
            return std::isspace(static_cast<unsigned char>(ch)) != 0;
        }).base();
    std::string trimmed(firstNonSpace, lastNonSpace);

    if (trimmed.empty() || trimmed == "." || trimmed == ".." ||
        trimmed.size() > kMaxDeviceNameBytes) {
        return std::string(fallbackUdid);
    }
    return trimmed;
}

std::string formatDisambiguated(std::string_view baseName, std::string_view suffixToken) {
    const std::string suffix = " (" + std::string(suffixToken) + ")";
    if (suffix.size() >= kMaxDeviceNameBytes) {
        return truncateUtf8(suffixToken, kMaxDeviceNameBytes);
    }
    const std::size_t maxBase = kMaxDeviceNameBytes - suffix.size();
    return truncateUtf8(baseName, maxBase) + suffix;
}

} // namespace

bool DevicePath::isSafe(std::string_view path) noexcept {
    for (const char ch : path) {
        if (isAsciiControl(static_cast<unsigned char>(ch))) {
            return false;
        }
    }

    std::size_t pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == '/') {
            ++pos;
        }
        if (pos >= path.size()) {
            break;
        }
        const std::size_t slash = path.find('/', pos);
        const std::string_view segment =
            (slash == std::string_view::npos) ? path.substr(pos) : path.substr(pos, slash - pos);
        if (segment == "." || segment == "..") {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }
    return true;
}

std::optional<ParsedPath> DevicePath::split(std::string_view path) {
    if (!isSafe(path)) {
        return std::nullopt;
    }

    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos < path.size()) {
        while (pos < path.size() && path[pos] == '/') {
            ++pos;
        }
        if (pos >= path.size()) {
            break;
        }
        const std::size_t slash = path.find('/', pos);
        if (slash == std::string_view::npos) {
            parts.push_back(path.substr(pos));
            break;
        }
        parts.push_back(path.substr(pos, slash - pos));
        pos = slash + 1;
    }

    if (parts.empty()) {
        return ParsedPath{.isRoot = true, .deviceName = {}, .innerPath = {}};
    }

    ParsedPath parsed{.isRoot = false, .deviceName = std::string(parts.front()), .innerPath = {}};
    for (std::size_t index = 1; index < parts.size(); ++index) {
        if (!parsed.innerPath.empty()) {
            parsed.innerPath.push_back('/');
        }
        parsed.innerPath.append(parts[index]);
    }
    return parsed;
}

std::pair<std::string, std::string> DevicePath::parentAndLeaf(std::string_view innerPath) {
    const std::size_t slash = innerPath.rfind('/');
    if (slash == std::string_view::npos) {
        return {"", std::string(innerPath)};
    }
    return {std::string(innerPath.substr(0, slash)), std::string(innerPath.substr(slash + 1))};
}

std::string DevicePath::toRemoteAfcPath(std::string_view innerPath) {
    if (innerPath.empty()) {
        return "/";
    }
    std::string out;
    out.reserve(innerPath.size() + 1);
    out.push_back('/');
    out.append(innerPath);
    return out;
}

bool DeviceTree::isValidUdid(std::string_view udid) noexcept {
    if (udid.empty() || udid.size() > kMaxUdidBytes) {
        return false;
    }
    const auto first = static_cast<unsigned char>(udid.front());
    if (std::isalnum(first) == 0) {
        return false;
    }
    for (const char ch : udid) {
        const auto uch = static_cast<unsigned char>(ch);
        if (std::isalnum(uch) == 0 && ch != '-' && ch != '_') {
            return false;
        }
    }
    return true;
}

std::vector<ResolvedDevice>
DeviceTree::resolveDevices(const std::vector<DeviceDescriptor> &rawDevices) {
    struct Candidate {
        std::string udid;
        std::string baseName;
    };

    std::set<std::string> seenUdids;
    std::vector<Candidate> candidates;
    candidates.reserve(rawDevices.size());
    std::map<std::string, std::size_t> nameCounts;

    for (const auto &raw : rawDevices) {
        if (!isValidUdid(raw.udid) || !seenUdids.insert(raw.udid).second) {
            continue;
        }
        std::string sanitized = sanitizeRawName(raw.rawName, raw.udid);
        ++nameCounts[sanitized];
        candidates.push_back(Candidate{.udid = raw.udid, .baseName = std::move(sanitized)});
    }

    // Count short-prefix collisions for any duplicated base name.
    constexpr std::size_t kShortPrefixLen = 8;
    std::map<std::string, std::size_t> shortDisambiguatedCounts;
    for (const auto &candidate : candidates) {
        if (nameCounts[candidate.baseName] > 1) {
            const std::string_view prefix =
                std::string_view(candidate.udid).substr(0, kShortPrefixLen);
            ++shortDisambiguatedCounts[formatDisambiguated(candidate.baseName, prefix)];
        }
    }

    std::vector<ResolvedDevice> resolved;
    resolved.reserve(candidates.size());
    for (const auto &candidate : candidates) {
        std::string finalName = candidate.baseName;
        if (nameCounts[candidate.baseName] > 1) {
            const std::string_view prefix =
                std::string_view(candidate.udid).substr(0, kShortPrefixLen);
            const std::string shortCandidate = formatDisambiguated(candidate.baseName, prefix);
            if (shortDisambiguatedCounts[shortCandidate] == 1) {
                finalName = shortCandidate;
            } else {
                finalName = formatDisambiguated(candidate.baseName, candidate.udid);
            }
        }
        resolved.push_back(
            ResolvedDevice{.displayName = std::move(finalName), .udid = candidate.udid});
    }

    std::ranges::sort(resolved, [](const ResolvedDevice &lhs, const ResolvedDevice &rhs) {
        const std::string lhsLower = asciiLower(lhs.displayName);
        const std::string rhsLower = asciiLower(rhs.displayName);
        if (lhsLower != rhsLower) {
            return lhsLower < rhsLower;
        }
        if (lhs.displayName != rhs.displayName) {
            return lhs.displayName < rhs.displayName;
        }
        return lhs.udid < rhs.udid;
    });

    return resolved;
}

tc4::pluginsdk::Entry DeviceTree::toWireEntry(const DeviceItem &item) {
    return tc4::pluginsdk::Entry{
        .name = item.name,
        .isDirectory = item.isFolder,
        .size = item.isFolder ? std::nullopt : item.size,
        .modifiedUnixSeconds = item.modifiedUnixSeconds,
        .posixPermissions = std::nullopt,
    };
}

} // namespace tc4::sample::iphone
