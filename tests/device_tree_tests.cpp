#include "device_tree.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

using namespace tc4::sample::iphone;

TEST_CASE("DevicePath splits root, device, and nested AFC paths", "[device_tree]") {
    const auto root = DevicePath::split("/");
    REQUIRE(root.has_value());
    CHECK(root->isRoot);
    CHECK(root->deviceName.empty());
    CHECK(root->innerPath.empty());

    const auto empty = DevicePath::split("");
    REQUIRE(empty.has_value());
    CHECK(empty->isRoot);

    const auto device = DevicePath::split("/Thierry's iPhone/");
    REQUIRE(device.has_value());
    CHECK_FALSE(device->isRoot);
    CHECK(device->deviceName == "Thierry's iPhone");
    CHECK(device->innerPath.empty());

    const auto file = DevicePath::split("//Thierry's iPhone//DCIM/100APPLE/IMG_0001.HEIC");
    REQUIRE(file.has_value());
    CHECK_FALSE(file->isRoot);
    CHECK(file->deviceName == "Thierry's iPhone");
    CHECK(file->innerPath == "DCIM/100APPLE/IMG_0001.HEIC");

    const auto [parent, leaf] = DevicePath::parentAndLeaf(file->innerPath);
    CHECK(parent == "DCIM/100APPLE");
    CHECK(leaf == "IMG_0001.HEIC");

    CHECK(DevicePath::toRemoteAfcPath("") == "/");
    CHECK(DevicePath::toRemoteAfcPath("DCIM/IMG_0001.HEIC") == "/DCIM/IMG_0001.HEIC");
}

TEST_CASE("DevicePath rejects traversal, dot segments, and control characters", "[device_tree]") {
    CHECK(DevicePath::isSafe("/iPhone/DCIM/IMG_0001.HEIC"));
    CHECK_FALSE(DevicePath::isSafe("/iPhone/../../etc/passwd"));
    CHECK_FALSE(DevicePath::isSafe("/../secret"));
    CHECK_FALSE(DevicePath::isSafe("/iPhone/./DCIM"));
    CHECK_FALSE(DevicePath::isSafe("/iPhone/DCIM\n/bad"));
    CHECK_FALSE(DevicePath::isSafe("/iPhone/DCIM\r/bad"));

    const std::string withNul = std::string("/iPhone/DCIM") + '\0' + "x";
    CHECK_FALSE(DevicePath::isSafe(withNul));
    CHECK_FALSE(DevicePath::split("/iPhone/../other").has_value());
}

TEST_CASE("DeviceTree validates UDID allowlist against option injection", "[device_tree]") {
    CHECK(DeviceTree::isValidUdid("00008110-001A2B3C4D5E6F78"));
    CHECK(DeviceTree::isValidUdid("0123456789abcdef0123456789abcdef01234567"));

    CHECK_FALSE(DeviceTree::isValidUdid(""));
    CHECK_FALSE(DeviceTree::isValidUdid("-u"));
    CHECK_FALSE(DeviceTree::isValidUdid("--debug"));
    CHECK_FALSE(DeviceTree::isValidUdid("00008110;rm -rf /"));
    CHECK_FALSE(DeviceTree::isValidUdid("00008110/bad"));
    CHECK_FALSE(DeviceTree::isValidUdid("00008110 bad"));
    CHECK_FALSE(DeviceTree::isValidUdid(std::string(129, 'a')));
}

TEST_CASE("DeviceTree sanitizes names and disambiguates duplicate device names", "[device_tree]") {
    const std::vector<DeviceDescriptor> raw = {
        DeviceDescriptor{.udid = "00008110-AAAA111122223333", .rawName = "iPhone"},
        DeviceDescriptor{.udid = "00008120-BBBB111122223333", .rawName = "iPhone"},
        DeviceDescriptor{.udid = "00008130-CCCC111122223333", .rawName = "  Work/iPad  "},
        DeviceDescriptor{.udid = "00008140-DDDD111122223333", .rawName = ""},
        DeviceDescriptor{.udid = "00008150-EEEE111122223333", .rawName = ".."},
        DeviceDescriptor{.udid = "00008160-FFFF111122223333", .rawName = "."},
        DeviceDescriptor{.udid = "00008170-1111222233334444", .rawName = std::string(300, 'x')},
        DeviceDescriptor{.udid = "--evil-udid", .rawName = "Ignored"},
    };

    const auto resolved = DeviceTree::resolveDevices(raw);
    REQUIRE(resolved.size() == 7);

    // Verify duplicates disambiguated cleanly with 8-char UDID prefix.
    bool sawFirst = false;
    bool sawSecond = false;
    bool sawSanitizedSlash = false;
    bool sawEmptyFallback = false;
    bool sawDotDotFallback = false;
    bool sawDotFallback = false;
    bool sawLongFallback = false;

    for (const auto &dev : resolved) {
        CHECK(dev.displayName.size() <= kMaxDeviceNameBytes);
        if (dev.udid == "00008110-AAAA111122223333") {
            CHECK(dev.displayName == "iPhone (00008110)");
            sawFirst = true;
        } else if (dev.udid == "00008120-BBBB111122223333") {
            CHECK(dev.displayName == "iPhone (00008120)");
            sawSecond = true;
        } else if (dev.udid == "00008130-CCCC111122223333") {
            CHECK(dev.displayName == "Work-iPad");
            sawSanitizedSlash = true;
        } else if (dev.udid == "00008140-DDDD111122223333") {
            CHECK(dev.displayName == "00008140-DDDD111122223333");
            sawEmptyFallback = true;
        } else if (dev.udid == "00008150-EEEE111122223333") {
            CHECK(dev.displayName == "00008150-EEEE111122223333");
            sawDotDotFallback = true;
        } else if (dev.udid == "00008160-FFFF111122223333") {
            CHECK(dev.displayName == "00008160-FFFF111122223333");
            sawDotFallback = true;
        } else if (dev.udid == "00008170-1111222233334444") {
            CHECK(dev.displayName == "00008170-1111222233334444");
            sawLongFallback = true;
        }
    }

    CHECK(sawFirst);
    CHECK(sawSecond);
    CHECK(sawSanitizedSlash);
    CHECK(sawEmptyFallback);
    CHECK(sawDotDotFallback);
    CHECK(sawDotFallback);
    CHECK(sawLongFallback);
}

TEST_CASE("DeviceTree escalates to full UDID when 8-char prefix collides", "[device_tree]") {
    const std::vector<DeviceDescriptor> raw = {
        DeviceDescriptor{.udid = "00008110-AAAA", .rawName = "iPhone"},
        DeviceDescriptor{.udid = "00008110-BBBB", .rawName = "iPhone"},
    };
    const auto resolved = DeviceTree::resolveDevices(raw);
    REQUIRE(resolved.size() == 2);
    CHECK(resolved[0].displayName == "iPhone (00008110-AAAA)");
    CHECK(resolved[1].displayName == "iPhone (00008110-BBBB)");
}
