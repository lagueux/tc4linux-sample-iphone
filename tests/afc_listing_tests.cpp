#include "afc_listing.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace tc4::sample::iphone;

TEST_CASE("AFCListing parses regular file lines with exact size and UTC timestamp", "[afc_listing]") {
    const auto item = AFCListing::parseListingLine(
        "-rw-r--r--    1 mobile mobile    2094466 12 Jul 2021 13:28:13 IMG_0028.HEIC");
    REQUIRE(item.has_value());
    CHECK(item->name == "IMG_0028.HEIC");
    CHECK_FALSE(item->isFolder);
    REQUIRE(item->size.has_value());
    CHECK(*item->size == 2094466);
    REQUIRE(item->modifiedUnixSeconds.has_value());
    // 2021-07-12T13:28:13Z == 1626096493
    CHECK(*item->modifiedUnixSeconds == 1626096493.0);
}

TEST_CASE("AFCListing parses directories without size and strips ANSI escapes", "[afc_listing]") {
    const auto item = AFCListing::parseListingLine(
        "drwxr-xr-x    2 mobile mobile        384 03 May 2025 13:23:00 \x1b[36m100APPLE\x1b[0m");
    REQUIRE(item.has_value());
    CHECK(item->name == "100APPLE");
    CHECK(item->isFolder);
    CHECK_FALSE(item->size.has_value());
}

TEST_CASE("AFCListing preserves multiple spaces and drops edge/unsafe lines", "[afc_listing]") {
    const auto spaced = AFCListing::parseListingLine(
        "-rw-r--r--    1 mobile mobile       1024 01 Jan 2024 00:00:00 My  Great  File.pdf");
    REQUIRE(spaced.has_value());
    CHECK(spaced->name == "My  Great  File.pdf");

    // Filenames literally named "[disconnected]" or "No device found.txt" parse cleanly!
    const auto tricky1 = AFCListing::parseListingLine(
        "-rw-r--r--    1 mobile mobile         42 01 Jan 2024 00:00:00 [disconnected]");
    REQUIRE(tricky1.has_value());
    CHECK(tricky1->name == "[disconnected]");

    const auto tricky2 = AFCListing::parseListingLine(
        "-rw-r--r--    1 mobile mobile         99 01 Jan 2024 00:00:00 No device found.txt");
    REQUIRE(tricky2.has_value());
    CHECK(tricky2->name == "No device found.txt");

    // Dropped lines: dot entries, symlinks, zeroed failed-stat rows (nlink == 0), control/slash, junk.
    CHECK_FALSE(AFCListing::parseListingLine(
                    "drwxr-xr-x    2 mobile mobile         64 01 Jan 2024 00:00:00 .")
                    .has_value());
    CHECK_FALSE(AFCListing::parseListingLine(
                    "drwxr-xr-x    2 mobile mobile         64 01 Jan 2024 00:00:00 ..")
                    .has_value());
    CHECK_FALSE(AFCListing::parseListingLine(
                    "lrwxrwxrwx    1 mobile mobile         12 01 Jan 2024 00:00:00 link")
                    .has_value());
    CHECK_FALSE(AFCListing::parseListingLine(
                    "-rw-r--r--    0 mobile mobile          0 01 Jan 1970 00:00:00 broken_stat")
                    .has_value());
    CHECK_FALSE(AFCListing::parseListingLine(
                    "-rw-r--r--    1 mobile mobile         10 01 Jan 2024 00:00:00 bad/name")
                    .has_value());
    CHECK_FALSE(AFCListing::parseListingLine(
                    "-rw-r--r--    1 mobile mobile         10 01 Jan 2024 00:00:00 bad\x07name")
                    .has_value());
    CHECK_FALSE(AFCListing::parseListingLine("total 123").has_value());
    CHECK_FALSE(AFCListing::parseListingLine("[disconnected]").has_value());
    CHECK_FALSE(AFCListing::parseListingLine("Error: Failed to list '/nope'").has_value());
    CHECK_FALSE(AFCListing::parseListingLine("").has_value());
}

TEST_CASE("AFCListing parses afcclient info JSON (numeric and string fields)", "[afc_listing]") {
    const auto reg = AFCListing::parseInfoJson(
        R"({"st_size": 2094466, "st_ifmt": "S_IFREG", "st_mtime": 1626096493000000000, "st_nlink": 1})",
        "IMG_0028.HEIC");
    REQUIRE(reg.has_value());
    CHECK(reg->name == "IMG_0028.HEIC");
    CHECK_FALSE(reg->isFolder);
    CHECK(reg->size == 2094466);
    CHECK(reg->modifiedUnixSeconds == 1626096493.0);

    const auto dir = AFCListing::parseInfoJson(
        R"({"st_size": "384", "st_ifmt": "S_IFDIR", "st_mtime": "1746278580000000000"})",
        "100APPLE");
    REQUIRE(dir.has_value());
    CHECK(dir->isFolder);
    CHECK_FALSE(dir->size.has_value());
    CHECK(dir->modifiedUnixSeconds == 1746278580.0);

    CHECK_FALSE(AFCListing::parseInfoJson(R"({"st_ifmt": "S_IFLNK"})", "sym").has_value());
    CHECK_FALSE(AFCListing::parseInfoJson("not json", "x").has_value());
}

TEST_CASE("AFCListing error classifier handles silent exit-0, disconnects, and avoids filename false positives",
          "[afc_listing]") {
    // 1. Directory containing files named "[disconnected]" and "No device found.txt" succeeds cleanly!
    const ProcessResult trickyListing{
        .exitCode = 0,
        .stdoutBytes =
            "-rw-r--r--    1 mobile mobile         42 01 Jan 2024 00:00:00 [disconnected]\n"
            "-rw-r--r--    1 mobile mobile         99 01 Jan 2024 00:00:00 No device found.txt\n",
        .stderrBytes = "",
    };
    CHECK_FALSE(AFCListing::classifyError("afcclient", trickyListing).has_value());

    // 2. Actual standalone "[disconnected]" line triggers disconnect error.
    const ProcessResult disconnected{
        .exitCode = 0,
        .stdoutBytes =
            "-rw-r--r--    1 mobile mobile         42 01 Jan 2024 00:00:00 ok.jpg\n"
            "\n[disconnected]\n",
    };
    const auto discErr = AFCListing::classifyError("afcclient", disconnected);
    REQUIRE(discErr.has_value());
    CHECK(discErr->kind == tc4::pluginsdk::ErrorKind::Failed);
    CHECK(discErr->message.find("disconnected") != std::string::npos);

    // 3. WIFSIGNALED triggers disconnect error.
    const ProcessResult signaled{.exitCode = 130, .signaled = true, .termSignal = 2};
    const auto sigErr = AFCListing::classifyError("afcclient", signaled);
    REQUIRE(sigErr.has_value());
    CHECK(sigErr->kind == tc4::pluginsdk::ErrorKind::Failed);

    // 4. Silent exit-0 afcclient Error: Object not found -> NotFound.
    const ProcessResult notFound{
        .exitCode = 0,
        .stdoutBytes = "Error: Failed to list '/nope': Object not found (-8)\n",
    };
    const auto nfErr = AFCListing::classifyError("afcclient", notFound);
    REQUIRE(nfErr.has_value());
    CHECK(nfErr->kind == tc4::pluginsdk::ErrorKind::NotFound);

    // 5. Silent exit-0 Permission denied -> PermissionDenied.
    const ProcessResult permDenied{
        .exitCode = 0,
        .stdoutBytes = "Error: Failed to open '/secret': Permission denied (-9)\n",
    };
    const auto pdErr = AFCListing::classifyError("afcclient", permDenied);
    REQUIRE(pdErr.has_value());
    CHECK(pdErr->kind == tc4::pluginsdk::ErrorKind::PermissionDenied);

    // 6. Missing tool -> actionable message naming libimobiledevice-utils and usbmuxd.
    const ProcessResult missing{.toolNotFound = true};
    const auto missErr = AFCListing::classifyError("afcclient", missing);
    REQUIRE(missErr.has_value());
    CHECK(missErr->kind == tc4::pluginsdk::ErrorKind::Failed);
    CHECK(missErr->message.find("libimobiledevice-utils") != std::string::npos);
    CHECK(missErr->message.find("usbmuxd") != std::string::npos);

    // 7. usbmuxd unreachable -> actionable usbmuxd message.
    const ProcessResult noUsbmuxd{
        .exitCode = 255, .stderrBytes = "ERROR: Unable to retrieve device list!\n"};
    const auto muxErr = AFCListing::classifyError("idevice_id", noUsbmuxd);
    REQUIRE(muxErr.has_value());
    CHECK(muxErr->message.find("usbmuxd") != std::string::npos);

    // 8. Locked / unpaired device -> actionable Trust/unlock guidance.
    const ProcessResult locked{
        .exitCode = 1,
        .stderrBytes = "ERROR: Could not connect to lockdownd: Password protected (-17)\n"};
    const auto lockErr = AFCListing::classifyError("afcclient", locked);
    REQUIRE(lockErr.has_value());
    CHECK(lockErr->message.find("Trust This Computer") != std::string::npos);

    // 9. stderr "No device found" -> NotFound.
    const ProcessResult noDev{
        .exitCode = 1,
        .stderrBytes = "No device found. Plug in a device or pass UDID with -u.\n"};
    const auto noDevErr = AFCListing::classifyError("afcclient", noDev);
    REQUIRE(noDevErr.has_value());
    CHECK(noDevErr->kind == tc4::pluginsdk::ErrorKind::NotFound);
}
