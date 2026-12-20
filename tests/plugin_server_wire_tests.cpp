#include "fake_afc_source.hpp"
#include "iphone_file_system.hpp"
#include "pipe_test_client.hpp"

#include <tc4/pluginsdk/manifest.hpp>

#include <catch2/catch_test_macros.hpp>

#include <QFile>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <sys/stat.h>

using namespace tc4::sample::iphone;
using namespace tc4::sample::iphone::testutil;
using namespace tc4::pluginsdk;

TEST_CASE("PluginServer wire integration: hello, list, stat, pull read, and read-only enforcement",
          "[wire]") {
    ScopedTempDir tmp;
    auto src = std::make_shared<FakeAFCSource>();
    src->folders["iPhone/"] = {DeviceItem{.name = "DCIM", .isFolder = true}};
    src->folders["iPhone/DCIM"] = {
        DeviceItem{.name = "photo.bin", .isFolder = false, .size = 11}};
    src->files["iPhone/DCIM/photo.bin"] = "hello world";

    PipeTestClient client;
    client.startInProcess(makeIPhonePluginServer(
        src, IPhoneFileSystemOptions{.stagingRoot = tmp.path / "st", .stagingSafetyMarginBytes = 0}));

    // 1. Handshake confirms read-only fileSystemCapabilities == 0.
    const Hello hello = client.sendHello();
    CHECK(hello.id == kPluginId);
    CHECK(hello.displayName == kPluginDisplayName);
    CHECK(hello.sdkVersion == kSdkVersion);
    REQUIRE(hello.fileSystemCapabilities.has_value());
    CHECK(*hello.fileSystemCapabilities == 0);

    // 2. fs.list("/")
    client.sendRequest(2, method::list, Path{.path = "/"});
    const auto listFrames = client.readAllFor(2);
    REQUIRE_FALSE(listFrames.empty());
    std::vector<std::string> names;
    for (const auto &frame : listFrames) {
        CHECK_FALSE(frame.error.has_value());
        if (frame.payload) {
            const auto batch = decodePayload<Entries>(*frame.payload);
            REQUIRE(batch.has_value());
            for (const auto &e : batch->entries) {
                names.push_back(e.name);
            }
        }
    }
    CHECK(names == std::vector<std::string>{"iPhone"});

    // 3. fs.stat
    client.sendRequest(3, method::stat, Path{.path = "/iPhone/DCIM/photo.bin"});
    const auto statResp = client.readResponse();
    REQUIRE(statResp.has_value());
    REQUIRE_FALSE(statResp->error.has_value());
    const auto statEntry = decodePayload<Entry>(*statResp->payload);
    REQUIRE(statEntry.has_value());
    CHECK(statEntry->size == 11);

    // 4. fs.openRead (offset 6) + fs.readChunk + fs.closeRead
    client.sendRequest(4, method::openRead, OpenRead{.path = "/iPhone/DCIM/photo.bin", .offset = 6});
    const auto openResp = client.readResponse();
    REQUIRE(openResp.has_value());
    REQUIRE_FALSE(openResp->error.has_value());
    const auto handle = decodePayload<Handle>(*openResp->payload);
    REQUIRE(handle.has_value());

    QByteArray readData;
    int reqId = 5;
    for (;;) {
        client.sendRequest(reqId, method::readChunk, ReadChunk{.handle = handle->handle, .maxBytes = 2});
        const auto chunkResp = client.readResponse();
        REQUIRE(chunkResp.has_value());
        REQUIRE_FALSE(chunkResp->error.has_value());
        const auto chunk = decodePayload<Chunk>(*chunkResp->payload);
        REQUIRE(chunk.has_value());
        if (chunk->data.isEmpty()) {
            break;
        }
        readData.append(chunk->data);
        ++reqId;
    }
    CHECK(readData == QByteArray("world"));

    client.sendRequest(++reqId, method::closeRead, Handle{.handle = handle->handle});
    const auto closeResp = client.readResponse();
    REQUIRE(closeResp.has_value());
    CHECK_FALSE(closeResp->error.has_value());

    // 5. All undeclared mutation methods rejected with NotSupported!
    client.sendRequest(++reqId, method::openWrite, OpenWrite{.path = "/iPhone/new.txt"});
    auto mutResp = client.readResponse();
    REQUIRE(mutResp.has_value());
    REQUIRE(mutResp->error.has_value());
    CHECK(mutResp->error->kind == ErrorKind::NotSupported);

    client.sendRequest(++reqId, method::remove, Delete{.path = "/iPhone/DCIM/photo.bin"});
    mutResp = client.readResponse();
    REQUIRE(mutResp.has_value());
    REQUIRE(mutResp->error.has_value());
    CHECK(mutResp->error->kind == ErrorKind::NotSupported);

    client.sendRequest(++reqId, method::makeDirectory, Path{.path = "/iPhone/NewDir"});
    mutResp = client.readResponse();
    REQUIRE(mutResp.has_value());
    REQUIRE(mutResp->error.has_value());
    CHECK(mutResp->error->kind == ErrorKind::NotSupported);

    client.sendRequest(
        ++reqId, method::rename, Rename{.path = "/iPhone/a", .newPath = "/iPhone/b", .copy = false});
    mutResp = client.readResponse();
    REQUIRE(mutResp.has_value());
    REQUIRE(mutResp->error.has_value());
    CHECK(mutResp->error->kind == ErrorKind::NotSupported);

    client.sendRequest(++reqId, method::probe, Path{.path = "/iPhone/a"});
    mutResp = client.readResponse();
    REQUIRE(mutResp.has_value());
    REQUIRE(mutResp->error.has_value());
    CHECK(mutResp->error->kind == ErrorKind::NotSupported);

    CHECK(client.finish() == 0);
}

TEST_CASE("PluginServer wire integration: long openRead emits keep-alive and honors method::cancel",
          "[wire]") {
    ScopedTempDir tmp;
    auto src = std::make_shared<FakeAFCSource>();
    src->folders["iPhone/"] = {DeviceItem{.name = "big.mov", .isFolder = false, .size = 500}};
    src->slowSteps = 500;
    src->slowStepDelay = std::chrono::milliseconds{20};

    PipeTestClient client;
    client.startInProcess(makeIPhonePluginServer(
        src,
        IPhoneFileSystemOptions{
            .progressInterval = std::chrono::milliseconds{10},
            .stagingRoot = tmp.path / "st",
            .stagingSafetyMarginBytes = 0,
        }));

    static_cast<void>(client.sendHello());

    client.sendRequest(2, method::openRead, OpenRead{.path = "/iPhone/big.mov", .offset = 0});
    const auto keepAlive = client.readResponse();
    REQUIRE(keepAlive.has_value());
    CHECK(keepAlive->id == 2);
    CHECK_FALSE(keepAlive->isFinal);
    REQUIRE(keepAlive->payload.has_value());
    const auto progress = decodePayload<WireProgress>(*keepAlive->payload);
    REQUIRE(progress.has_value());
    CHECK(progress->source == "/iPhone/big.mov");
    CHECK(progress->totalBytes == 500);

    client.sendRequest(3, method::cancel, Cancel{.id = 2});
    const auto remaining = client.readAllFor(2);
    REQUIRE_FALSE(remaining.empty());
    const auto &finalFrame = remaining.back();
    REQUIRE(finalFrame.error.has_value());
    CHECK(finalFrame.error->kind == ErrorKind::Cancelled);
    CHECK(src->wasCancelled());

    CHECK(client.finish() == 0);
}

TEST_CASE("Built iPhone.tc4lplugin bundle is symlink-free and speaks SDK 2 over real pipes",
          "[wire][bundle]") {
    const std::filesystem::path bundleDir(TC4_SAMPLE_IPHONE_BUNDLE_DIR);
    const std::filesystem::path manifestPath = bundleDir / "Contents" / "Resources" / "manifest.json";
    const std::filesystem::path executablePath = bundleDir / "Contents" / "Linux" / "iPhone";

    REQUIRE(std::filesystem::is_directory(bundleDir));
    REQUIRE(std::filesystem::is_regular_file(manifestPath));
    REQUIRE(std::filesystem::is_regular_file(executablePath));

    // Verify zero symlinks or special files anywhere in the bundle.
    for (const auto &entry : std::filesystem::recursive_directory_iterator(bundleDir)) {
        struct stat st {};
        REQUIRE(::lstat(entry.path().c_str(), &st) == 0);
        CHECK((S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)));
        CHECK_FALSE(S_ISLNK(st.st_mode));
        CHECK(entry.path().extension() != ".so");
    }

    // Verify executable permissions (owner-exec).
    struct stat execSt {};
    REQUIRE(::lstat(executablePath.c_str(), &execSt) == 0);
    CHECK((execSt.st_mode & S_IXUSR) != 0);

    // Verify manifest parses cleanly with SDK parser.
    QFile manifestFile(QString::fromStdString(manifestPath.string()));
    REQUIRE(manifestFile.open(QIODevice::ReadOnly));
    const auto parsed = parseManifest(manifestFile.readAll());
    REQUIRE(parsed.has_value());
    CHECK(parsed->id == kPluginId);
    CHECK(parsed->displayName == kPluginDisplayName);
    CHECK(parsed->executable == "iPhone");

    // Spawn the real bundle binary with empty PATH so it exercises missing-tool reporting cleanly.
    PipeTestClient client;
    client.launchProcess(executablePath.string(), {"PATH=/nonexistent", "HOME=/tmp"});

    const Hello hello = client.sendHello();
    CHECK(hello.id == kPluginId);
    CHECK(hello.displayName == kPluginDisplayName);
    REQUIRE(hello.fileSystemCapabilities.has_value());
    CHECK(*hello.fileSystemCapabilities == 0);

    client.sendRequest(2, method::openWrite, OpenWrite{.path = "/iPhone/test.txt"});
    const auto writeResp = client.readResponse();
    REQUIRE(writeResp.has_value());
    REQUIRE(writeResp->error.has_value());
    CHECK(writeResp->error->kind == ErrorKind::NotSupported);

    client.sendRequest(3, method::list, Path{.path = "/"});
    const auto listResp = client.readResponse();
    REQUIRE(listResp.has_value());
    REQUIRE(listResp->error.has_value());
    CHECK(listResp->error->kind == ErrorKind::Failed);
    CHECK(listResp->error->detail.find("libimobiledevice-utils") != std::string::npos);
    CHECK(listResp->error->detail.find("usbmuxd") != std::string::npos);

    CHECK(client.finish() == 0);
}
