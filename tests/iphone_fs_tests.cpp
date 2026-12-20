#include "fake_afc_source.hpp"
#include "iphone_file_system.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace tc4::sample::iphone;
using namespace tc4::sample::iphone::testutil;

namespace {

std::shared_ptr<FakeAFCSource> makeSampleSource() {
    auto src = std::make_shared<FakeAFCSource>();
    src->folders["iPhone/"] = {DeviceItem{.name = "DCIM", .isFolder = true}};
    src->folders["iPhone/DCIM"] = {DeviceItem{.name = "IMG_0001.HEIC",
                                              .isFolder = false,
                                              .size = 5,
                                              .modifiedUnixSeconds = 0.0}};
    src->files["iPhone/DCIM/IMG_0001.HEIC"] = "hello";
    return src;
}

std::vector<tc4::pluginsdk::Entry> collectList(IPhoneFileSystem &fs,
                                               const std::string &path,
                                               tc4::pluginsdk::HostServices &services) {
    std::vector<tc4::pluginsdk::Entry> all;
    fs.list(
        path,
        [&](std::vector<tc4::pluginsdk::Entry> batch) {
            all.insert(all.end(), batch.begin(), batch.end());
            return true;
        },
        services);
    return all;
}

} // namespace

TEST_CASE("IPhoneFileSystem declares zero write/mutation capabilities", "[iphone_fs]") {
    ScopedTempDir tmp;
    IPhoneFileSystem fs(makeSampleSource(), IPhoneFileSystemOptions{.stagingRoot = tmp.path / "st"});
    CHECK(tc4::pluginsdk::fileSystemCapabilitiesOf(fs) == 0);
}

TEST_CASE("IPhoneFileSystem lists devices, folders, stats, and refuses traversal", "[iphone_fs]") {
    ScopedTempDir tmp;
    IPhoneFileSystem fs(makeSampleSource(), IPhoneFileSystemOptions{.stagingRoot = tmp.path / "st"});
    tc4::pluginsdk::NoHostServices services;

    const auto rootEntries = collectList(fs, "/", services);
    REQUIRE(rootEntries.size() == 1);
    CHECK(rootEntries[0].name == "iPhone");
    CHECK(rootEntries[0].isDirectory);

    const auto dcimEntries = collectList(fs, "/iPhone/DCIM", services);
    REQUIRE(dcimEntries.size() == 1);
    CHECK(dcimEntries[0].name == "IMG_0001.HEIC");
    CHECK_FALSE(dcimEntries[0].isDirectory);
    CHECK(dcimEntries[0].size == 5);

    CHECK(fs.stat("/", services).isDirectory);
    CHECK(fs.stat("/iPhone", services).name == "iPhone");
    CHECK(fs.stat("/iPhone/DCIM/IMG_0001.HEIC", services).size == 5);
    CHECK_THROWS_AS(fs.stat("/iPhone/DCIM/missing", services), tc4::pluginsdk::PluginError);

    CHECK_THROWS_AS(collectList(fs, "/iPhone/../etc", services), tc4::pluginsdk::PluginError);
    CHECK_THROWS_AS(fs.stat("/iPhone/../etc", services), tc4::pluginsdk::PluginError);
    CHECK_THROWS_AS(fs.openRead("/iPhone/../etc", 0, services), tc4::pluginsdk::PluginError);
    CHECK_THROWS_AS(fs.openRead("/iPhone", 0, services), tc4::pluginsdk::PluginError);
    CHECK_THROWS_AS(fs.openRead("/iPhone/DCIM", 0, services), tc4::pluginsdk::PluginError);
}

TEST_CASE("IPhoneFileSystem surfaces helpful advice when no device is attached", "[iphone_fs]") {
    ScopedTempDir tmp;
    auto emptySource = std::make_shared<FakeAFCSource>();
    emptySource->deviceList.clear();
    IPhoneFileSystem fs(emptySource, IPhoneFileSystemOptions{.stagingRoot = tmp.path / "st"});
    tc4::pluginsdk::NoHostServices services;

    try {
        static_cast<void>(collectList(fs, "/", services));
        FAIL("Expected no-device advice");
    } catch (const tc4::pluginsdk::PluginError &err) {
        CHECK(err.kind() == tc4::pluginsdk::ErrorKind::Failed);
        CHECK(err.detail().find("No iPhone is reachable") != std::string::npos);
    }
}

TEST_CASE("IPhoneFileSystem openRead serves offsets, checks size/space, and leaves zero disk files",
          "[iphone_fs]") {
    ScopedTempDir tmp;
    const auto stagingRoot = tmp.path / "staging";
    auto src = makeSampleSource();
    IPhoneFileSystem fs(src,
                        IPhoneFileSystemOptions{
                            .stagingRoot = stagingRoot,
                            .stagingSafetyMarginBytes = 0,
                        });
    tc4::pluginsdk::NoHostServices services;

    // Offset 0
    {
        auto stream = fs.openRead("/iPhone/DCIM/IMG_0001.HEIC", 0, services);
        // Staging dir is already completely empty because payload was unlinked after open!
        CHECK(std::filesystem::is_empty(stagingRoot));
        CHECK(drainStream(*stream, services, 2) == QByteArray("hello"));
        stream->close();
    }

    // Mid-file offset
    {
        auto stream = fs.openRead("/iPhone/DCIM/IMG_0001.HEIC", 3, services);
        CHECK(drainStream(*stream, services, 2) == QByteArray("lo"));
        stream->close();
    }

    // Offset >= size yields clean EOF
    {
        auto stream = fs.openRead("/iPhone/DCIM/IMG_0001.HEIC", 50, services);
        CHECK(drainStream(*stream, services, 4).isEmpty());
        stream->close();
    }

    // Size mismatch (file changed during transfer)
    src->downloadedContentOverride = "changed-length";
    try {
        static_cast<void>(fs.openRead("/iPhone/DCIM/IMG_0001.HEIC", 0, services));
        FAIL("Expected size mismatch");
    } catch (const tc4::pluginsdk::PluginError &err) {
        CHECK(err.kind() == tc4::pluginsdk::ErrorKind::Failed);
        CHECK(err.detail().find("changed on the device") != std::string::npos);
    }
    CHECK(std::filesystem::is_empty(stagingRoot));
    src->downloadedContentOverride.reset();

    // Insufficient disk space rejected before download
    const int beforeDownloads = src->downloads();
    IPhoneFileSystem tightFs(src,
                             IPhoneFileSystemOptions{
                                 .stagingRoot = stagingRoot,
                                 .stagingSafetyMarginBytes = 1024,
                                 .diskSpaceChecker = std::make_shared<FakeDiskSpaceChecker>(100),
                             });
    CHECK_THROWS_AS(tightFs.openRead("/iPhone/DCIM/IMG_0001.HEIC", 0, services),
                    tc4::pluginsdk::PluginError);
    CHECK(src->downloads() == beforeDownloads);
}

TEST_CASE("IPhoneFileSystem long downloads report keep-alives and honor cancellation",
          "[iphone_fs]") {
    ScopedTempDir tmp;
    const auto stagingRoot = tmp.path / "staging";

    SECTION("reports monotonic progress when keep-alive is granted") {
        auto src = std::make_shared<FakeAFCSource>();
        src->folders["iPhone/"] = {
            DeviceItem{.name = "big.mov", .isFolder = false, .size = 10}};
        src->slowSteps = 10;
        src->slowStepDelay = std::chrono::milliseconds{15};

        IPhoneFileSystem fs(src,
                            IPhoneFileSystemOptions{
                                .progressInterval = std::chrono::milliseconds{10},
                                .stagingRoot = stagingRoot,
                                .stagingSafetyMarginBytes = 0,
                            });
        RecordingHostServices services(tc4::pluginsdk::hostsvc::singleReplyKeepAlive |
                                       tc4::pluginsdk::hostsvc::requestCancellation);

        auto stream = fs.openRead("/iPhone/big.mov", 0, services);
        CHECK(drainStream(*stream, services, 16).size() == 10);
        stream->close();

        const auto reports = services.reports();
        REQUIRE_FALSE(reports.empty());
        std::int64_t prev = -1;
        for (const auto &rep : reports) {
            CHECK(rep.source == "/iPhone/big.mov");
            CHECK(rep.totalBytes == 10);
            if (rep.bytesTransferred.has_value()) {
                CHECK(*rep.bytesTransferred >= prev);
                prev = *rep.bytesTransferred;
            }
        }
    }

    SECTION("does not emit progress reports when keep-alive is not granted") {
        auto src = std::make_shared<FakeAFCSource>();
        src->folders["iPhone/"] = {
            DeviceItem{.name = "big.mov", .isFolder = false, .size = 5}};
        src->slowSteps = 5;
        src->slowStepDelay = std::chrono::milliseconds{15};

        IPhoneFileSystem fs(src,
                            IPhoneFileSystemOptions{
                                .progressInterval = std::chrono::milliseconds{10},
                                .stagingRoot = stagingRoot,
                                .stagingSafetyMarginBytes = 0,
                            });
        RecordingHostServices services(/*granted=*/0);

        auto stream = fs.openRead("/iPhone/big.mov", 0, services);
        CHECK(drainStream(*stream, services, 16).size() == 5);
        stream->close();
        CHECK(services.reports().empty());
    }

    SECTION("report returning false cancels download and cleans staging dir") {
        auto src = std::make_shared<FakeAFCSource>();
        src->folders["iPhone/"] = {
            DeviceItem{.name = "big.mov", .isFolder = false, .size = 500}};
        src->slowSteps = 500;
        src->slowStepDelay = std::chrono::milliseconds{20};

        IPhoneFileSystem fs(src,
                            IPhoneFileSystemOptions{
                                .progressInterval = std::chrono::milliseconds{10},
                                .stagingRoot = stagingRoot,
                                .stagingSafetyMarginBytes = 0,
                            });
        RecordingHostServices services(tc4::pluginsdk::hostsvc::singleReplyKeepAlive,
                                       /*reportAnswer=*/false);

        try {
            static_cast<void>(fs.openRead("/iPhone/big.mov", 0, services));
            FAIL("Expected Cancelled");
        } catch (const tc4::pluginsdk::PluginError &err) {
            CHECK(err.kind() == tc4::pluginsdk::ErrorKind::Cancelled);
        }
        CHECK(src->wasCancelled());
        CHECK(std::filesystem::is_empty(stagingRoot));
    }

    SECTION("host stop_token cancels download and cleans staging dir") {
        auto src = std::make_shared<FakeAFCSource>();
        src->folders["iPhone/"] = {
            DeviceItem{.name = "big.mov", .isFolder = false, .size = 500}};
        src->slowSteps = 500;
        src->slowStepDelay = std::chrono::milliseconds{20};

        IPhoneFileSystem fs(src,
                            IPhoneFileSystemOptions{
                                .progressInterval = std::chrono::milliseconds{10},
                                .stagingRoot = stagingRoot,
                                .stagingSafetyMarginBytes = 0,
                            });
        RecordingHostServices services(tc4::pluginsdk::hostsvc::requestCancellation);

        std::jthread canceller([&services] {
            std::this_thread::sleep_for(std::chrono::milliseconds{40});
            services.requestStop();
        });

        try {
            static_cast<void>(fs.openRead("/iPhone/big.mov", 0, services));
            FAIL("Expected Cancelled");
        } catch (const tc4::pluginsdk::PluginError &err) {
            CHECK(err.kind() == tc4::pluginsdk::ErrorKind::Cancelled);
        }
        CHECK(src->wasCancelled());
        CHECK(std::filesystem::is_empty(stagingRoot));
    }

    SECTION("steadily progressing download succeeds past stall window while stalled download fails") {
        // Steadily writes 10 bytes at 40ms intervals (~400ms total > 150ms stall window) -> PASS.
        auto slowSrc = std::make_shared<FakeAFCSource>();
        slowSrc->folders["iPhone/"] = {
            DeviceItem{.name = "prores.mov", .isFolder = false, .size = 10}};
        slowSrc->slowSteps = 10;
        slowSrc->slowStepDelay = std::chrono::milliseconds{40};

        IPhoneFileSystem progressingFs(slowSrc,
                                       IPhoneFileSystemOptions{
                                           .progressInterval = std::chrono::milliseconds{20},
                                           .downloadStallTimeout = std::chrono::milliseconds{150},
                                           .stagingRoot = stagingRoot,
                                           .stagingSafetyMarginBytes = 0,
                                       });
        RecordingHostServices services(tc4::pluginsdk::hostsvc::singleReplyKeepAlive |
                                       tc4::pluginsdk::hostsvc::requestCancellation);
        auto stream = progressingFs.openRead("/iPhone/prores.mov", 0, services);
        CHECK(drainStream(*stream, services, 16) == QByteArray(10, '*'));
        stream->close();
        CHECK(std::filesystem::is_empty(stagingRoot));

        // Stalled download writes nothing past 150ms stall window -> FAIL + cancel + cleanup.
        auto stalledSrc = std::make_shared<FakeAFCSource>();
        stalledSrc->folders["iPhone/"] = {
            DeviceItem{.name = "hung.mov", .isFolder = false, .size = 10}};
        stalledSrc->stallWithoutWriting = true;

        IPhoneFileSystem stalledFs(stalledSrc,
                                   IPhoneFileSystemOptions{
                                       .progressInterval = std::chrono::milliseconds{20},
                                       .downloadStallTimeout = std::chrono::milliseconds{150},
                                       .stagingRoot = stagingRoot,
                                       .stagingSafetyMarginBytes = 0,
                                   });
        try {
            static_cast<void>(stalledFs.openRead("/iPhone/hung.mov", 0, services));
            FAIL("Expected stall failure");
        } catch (const tc4::pluginsdk::PluginError &err) {
            CHECK(err.kind() == tc4::pluginsdk::ErrorKind::Failed);
            CHECK(err.detail().find("stalled") != std::string::npos);
        }
        CHECK(stalledSrc->wasCancelled());
        CHECK(std::filesystem::is_empty(stagingRoot));
    }
}
