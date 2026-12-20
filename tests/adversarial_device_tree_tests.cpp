// Adversarial DeviceTree / DevicePath / AFCListing coverage: pathological device names,
// deterministic duplicate disambiguation, traversal rejection, and symlink refusal.
#include "afc_listing.hpp"
#include "device_tree.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <vector>

using namespace tc4::sample::iphone;

namespace {

bool isSingleSafeSegment(const std::string &name) {
    if (name.empty() || name == "." || name == ".." || name.size() > kMaxDeviceNameBytes) {
        return false;
    }
    for (const char ch : name) {
        const auto uch = static_cast<unsigned char>(ch);
        if (ch == '/' || uch < 0x20U || uch == 0x7FU) {
            return false;
        }
    }
    // The display name must round-trip through DevicePath::split as exactly one device segment.
    const auto parsed = DevicePath::split("/" + name);
    return parsed.has_value() && !parsed->isRoot && parsed->deviceName == name &&
           parsed->innerPath.empty();
}

std::string displayNameFor(const std::vector<ResolvedDevice> &resolved, const std::string &udid) {
    for (const auto &dev : resolved) {
        if (dev.udid == udid) {
            return dev.displayName;
        }
    }
    return "<missing>";
}

} // namespace

TEST_CASE("DeviceTree pathological device names fall back to UDID or sanitize to one safe segment",
          "[device_tree][adversarial]") {
    // Multi-byte UTF-8 name of 256 bytes (128 x U+00E9 'é') exceeds the 255-byte cap.
    std::string longUtf8;
    for (int i = 0; i < 128; ++i) {
        longUtf8 += "\xC3\xA9";
    }
    REQUIRE(longUtf8.size() == 256);

    // Exactly 255 bytes is accepted unchanged.
    const std::string exact255(kMaxDeviceNameBytes, 'n');

    const std::vector<DeviceDescriptor> raw = {
        DeviceDescriptor{.udid = "UDID00000001", .rawName = "   \t  "},
        DeviceDescriptor{.udid = "UDID00000002", .rawName = std::string("\x01\x02\x1b\x7f", 4)},
        DeviceDescriptor{.udid = "UDID00000003", .rawName = std::string(".\x01", 2)},
        DeviceDescriptor{.udid = "UDID00000004", .rawName = " .. "},
        DeviceDescriptor{.udid = "UDID00000005", .rawName = longUtf8},
        DeviceDescriptor{.udid = "UDID00000006", .rawName = exact255},
        DeviceDescriptor{.udid = "UDID00000007", .rawName = "../../etc/passwd"},
        DeviceDescriptor{.udid = "UDID00000008", .rawName = "/"},
        DeviceDescriptor{.udid = "UDID00000009", .rawName = std::string("Bob\nPhone\0x", 11)},
        DeviceDescriptor{.udid = "UDID00000010", .rawName = "\xC3\xA9t\xC3\xA9 iPhone"},
    };

    const auto resolved = DeviceTree::resolveDevices(raw);
    REQUIRE(resolved.size() == raw.size());

    // Whitespace-only, control-only, dot-after-stripping, dotdot, and > 255 bytes -> UDID.
    CHECK(displayNameFor(resolved, "UDID00000001") == "UDID00000001");
    CHECK(displayNameFor(resolved, "UDID00000002") == "UDID00000002");
    CHECK(displayNameFor(resolved, "UDID00000003") == "UDID00000003");
    CHECK(displayNameFor(resolved, "UDID00000004") == "UDID00000004");
    CHECK(displayNameFor(resolved, "UDID00000005") == "UDID00000005");
    CHECK(displayNameFor(resolved, "UDID00000006") == exact255);

    // Slashes never survive into a display name; traversal text becomes an inert single segment.
    CHECK(displayNameFor(resolved, "UDID00000007") == "..-..-etc-passwd");
    CHECK(displayNameFor(resolved, "UDID00000008") == "-");
    // Control characters (newline, NUL) are stripped.
    CHECK(displayNameFor(resolved, "UDID00000009") == "BobPhonex");
    // Legit non-ASCII names are preserved byte-for-byte.
    CHECK(displayNameFor(resolved, "UDID00000010") == "\xC3\xA9t\xC3\xA9 iPhone");

    for (const auto &dev : resolved) {
        INFO("displayName=" << dev.displayName << " udid=" << dev.udid);
        CHECK(isSingleSafeSegment(dev.displayName));
    }
}

TEST_CASE("DeviceTree duplicate disambiguation is deterministic regardless of discovery order",
          "[device_tree][adversarial]") {
    std::vector<DeviceDescriptor> raw = {
        DeviceDescriptor{.udid = "00008110-AAAA111122223333", .rawName = "iPhone"},
        DeviceDescriptor{.udid = "00008120-BBBB111122223333", .rawName = "iPhone"},
        DeviceDescriptor{.udid = "00008130-CCCC111122223333", .rawName = "Work/iPad"},
        DeviceDescriptor{.udid = "00008140-DDDD111122223333", .rawName = "Work-iPad"},
        DeviceDescriptor{.udid = "00008150-EEEE111122223333", .rawName = "IPHONE"},
        // Duplicate UDID reported twice by idevice_id is collapsed (first wins).
        DeviceDescriptor{.udid = "00008110-AAAA111122223333", .rawName = "Imposter"},
    };

    const auto baseline = DeviceTree::resolveDevices(raw);
    REQUIRE(baseline.size() == 5);
    CHECK(displayNameFor(baseline, "00008110-AAAA111122223333") == "iPhone (00008110)");
    CHECK(displayNameFor(baseline, "00008120-BBBB111122223333") == "iPhone (00008120)");
    // "Work/iPad" sanitizes to "Work-iPad" and collides with a real "Work-iPad": both disambiguated.
    CHECK(displayNameFor(baseline, "00008130-CCCC111122223333") == "Work-iPad (00008130)");
    CHECK(displayNameFor(baseline, "00008140-DDDD111122223333") == "Work-iPad (00008140)");
    // Case-different names are distinct (no disambiguation needed).
    CHECK(displayNameFor(baseline, "00008150-EEEE111122223333") == "IPHONE");

    // Every distinct display name is unique.
    std::vector<std::string> names;
    for (const auto &dev : baseline) {
        names.push_back(dev.displayName);
    }
    std::ranges::sort(names);
    CHECK(std::ranges::adjacent_find(names) == names.end());

    // Reversing / rotating discovery order (keeping the first-seen duplicate UDID first)
    // yields byte-identical output.
    std::vector<DeviceDescriptor> reordered(raw.begin(), raw.end() - 1);
    std::ranges::reverse(reordered);
    CHECK(DeviceTree::resolveDevices(reordered) == baseline);
    std::ranges::rotate(reordered, reordered.begin() + 2);
    CHECK(DeviceTree::resolveDevices(reordered) == baseline);
}

TEST_CASE("DevicePath rejects every traversal / control-character variant",
          "[device_tree][adversarial]") {
    const std::vector<std::string> hostile = {
        "..",
        "/..",
        "/../",
        "/iPhone/..",
        "/iPhone/../",
        "/iPhone/DCIM/../../..",
        "//iPhone//..//etc",
        "/iPhone/./x",
        "/iPhone/.",
        std::string("/iPhone/DCIM\0/../x", 18),
        std::string("/iPhone/a\0b", 11),
        "/iPhone/a\tb",
        "/iPhone/a\x1b[31mred",
        "/iPhone/a\x7f",
        "/iPhone\n/DCIM",
    };
    for (const auto &path : hostile) {
        INFO("path bytes=" << path.size());
        CHECK_FALSE(DevicePath::isSafe(path));
        CHECK_FALSE(DevicePath::split(path).has_value());
    }

    // Names merely *containing* dots remain legal (not traversal).
    CHECK(DevicePath::isSafe("/iPhone/...")); // three dots is a valid filename
    CHECK(DevicePath::isSafe("/iPhone/..hidden"));
    CHECK(DevicePath::isSafe("/iPhone/file..txt"));
    CHECK(DevicePath::isSafe("/iPhone/No device found.txt"));
    CHECK(DevicePath::isSafe("/iPhone/[disconnected]"));
}

TEST_CASE("Symlink entries are refused by both listing and info parsers",
          "[device_tree][adversarial]") {
    // Symlinks pointing outside the AFC jail never appear in a listing...
    CHECK_FALSE(AFCListing::parseListingLine(
                    "lrwxr-xr-x    1 mobile mobile         11 01 Jan 2024 00:00:00 escape -> /etc")
                    .has_value());
    CHECK_FALSE(AFCListing::parseListingLine(
                    "\x1b[35mlrwxr-xr-x\x1b[0m    1 mobile mobile   11 01 Jan 2024 00:00:00 link")
                    .has_value());
    // ...and are refused by stat/open (info JSON S_IFLNK).
    CHECK_FALSE(AFCListing::parseInfoJson(
                    R"({"st_ifmt":"S_IFLNK","st_size":11,"LinkTarget":"/etc/passwd"})", "escape")
                    .has_value());
    // Missing / non-string st_ifmt is refused rather than guessed.
    CHECK_FALSE(AFCListing::parseInfoJson(R"({"st_size":11})", "x").has_value());
    CHECK_FALSE(AFCListing::parseInfoJson(R"({"st_ifmt":7})", "x").has_value());
    // Leaf names that are traversal or contain separators/control chars are refused.
    CHECK_FALSE(AFCListing::parseInfoJson(R"({"st_ifmt":"S_IFREG"})", "..").has_value());
    CHECK_FALSE(AFCListing::parseInfoJson(R"({"st_ifmt":"S_IFREG"})", "a/b").has_value());
    CHECK_FALSE(AFCListing::parseInfoJson(R"({"st_ifmt":"S_IFREG"})", "a\nb").has_value());
}
