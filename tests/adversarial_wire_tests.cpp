// Adversarial SDK 2 wire tests: honest read-only contract over in-process pipes, plus REAL
// `iPhone` bundle binary end-to-end against POSIX mock tools on PATH (no hardware, no
// libimobiledevice-utils), XDG staging, cancellation, and concurrent-instance sweep safety.
#include "fake_afc_source.hpp"
#include "fake_cli_tools.hpp"
#include "iphone_file_system.hpp"
#include "pipe_test_client.hpp"
#include "staging.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <sys/stat.h>

using namespace tc4::sample::iphone;
using namespace tc4::sample::iphone::testutil;
using namespace tc4::pluginsdk;

namespace {

const std::filesystem::path kBundleExe =
    std::filesystem::path(TC4_SAMPLE_IPHONE_BUNDLE_DIR) / "Contents" / "Linux" / "iPhone";

struct ListResult {
    std::vector<std::string> names;
    std::optional<ErrorPayload> error;
    int payloadFrames = 0;
};

ListResult listPath(PipeTestClient &client, int id, const std::string &path) {
    client.sendRequest(id, method::list, Path{.path = path});
    ListResult out;
    for (const auto &frame : client.readAllFor(id, std::chrono::seconds{10})) {
        if (frame.error) {
            out.error = frame.error;
            continue;
        }
        if (frame.payload && !frame.payload->isEmpty()) {
            const auto batch = decodePayload<Entries>(*frame.payload);
            if (batch) {
                ++out.payloadFrames;
                for (const auto &e : batch->entries) {
                    out.names.push_back(e.name);
                }
            }
        }
    }
    return out;
}

std::optional<ErrorPayload> expectError(PipeTestClient &client, int id, const std::string &m,
                                        const QByteArray &payload) {
    client.sendRequest(id, m, payload);
    const auto resp = client.readResponse(std::chrono::seconds{10});
    REQUIRE(resp.has_value());
    CHECK(resp->id == id);
    return resp->error;
}

QByteArray readWholeFile(PipeTestClient &client, int &nextId, const std::string &path,
                         std::uint64_t offset, std::optional<ErrorPayload> *openError = nullptr) {
    client.sendRequest(nextId, method::openRead, OpenRead{.path = path, .offset = offset});
    std::optional<Response> openResp;
    for (;;) { // skip negotiated keep-alives
        openResp = client.readResponse(std::chrono::seconds{10});
        REQUIRE(openResp.has_value());
        if (openResp->isFinal || openResp->error) {
            break;
        }
    }
    ++nextId;
    if (openResp->error) {
        if (openError != nullptr) {
            *openError = openResp->error;
        }
        return {};
    }
    const auto handle = decodePayload<Handle>(*openResp->payload);
    REQUIRE(handle.has_value());
    QByteArray all;
    for (;;) {
        client.sendRequest(nextId++, method::readChunk, ReadChunk{.handle = handle->handle, .maxBytes = 7});
        const auto chunkResp = client.readResponse();
        REQUIRE(chunkResp.has_value());
        REQUIRE_FALSE(chunkResp->error.has_value());
        const auto chunk = decodePayload<Chunk>(*chunkResp->payload);
        REQUIRE(chunk.has_value());
        if (chunk->data.isEmpty()) {
            break;
        }
        all.append(chunk->data);
    }
    client.sendRequest(nextId, method::closeRead, Handle{.handle = handle->handle});
    const auto closeResp = client.readResponse();
    REQUIRE(closeResp.has_value());
    CHECK_FALSE(closeResp->error.has_value());
    ++nextId;
    return all;
}

std::size_t countEntries(const std::filesystem::path &dir) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        return 0;
    }
    std::size_t n = 0;
    for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
         it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        ++n;
    }
    return n;
}

struct RealPluginEnv {
    ScopedTempDir tmp;
    std::filesystem::path bin = tmp.path / "fake-bin";
    std::filesystem::path log = tmp.path / "log";
    std::filesystem::path home = tmp.path / "home";
    std::filesystem::path xdg = tmp.path / "xdg";
    std::filesystem::path stagingRoot = xdg / "tc4linux-sample-iphone";

    RealPluginEnv() {
        writeStandardFakeTools(bin);
        std::filesystem::create_directories(log);
        std::filesystem::create_directories(home);
        std::filesystem::create_directories(xdg);
    }

    [[nodiscard]] std::vector<std::string> childEnv() const {
        return {"PATH=" + bin.string(), "HOME=" + home.string(), "XDG_CACHE_HOME=" + xdg.string(),
                "TC4_FAKE_LOG=" + log.string()};
    }
};

} // namespace

TEST_CASE("Wire contract: SDK 2 hello with zero fs capabilities and every mutation NotSupported",
          "[wire][adversarial]") {
    ScopedTempDir tmp;
    auto src = std::make_shared<FakeAFCSource>();
    src->folders["iPhone/"] = {DeviceItem{.name = "a.txt", .isFolder = false, .size = 1}};
    src->files["iPhone/a.txt"] = "a";

    PipeTestClient client;
    client.startInProcess(makeIPhonePluginServer(
        src, IPhoneFileSystemOptions{.stagingRoot = tmp.path / "st", .stagingSafetyMarginBytes = 0}));

    const Hello hello = client.sendHello();
    CHECK(hello.sdkVersion == 2);
    REQUIRE(hello.fileSystemCapabilities.has_value());
    CHECK(*hello.fileSystemCapabilities == 0);

    int id = 10;
    const auto notSupported = [&](const char *m, const QByteArray &payload) {
        INFO("method=" << m);
        const auto err = expectError(client, id++, m, payload);
        REQUIRE(err.has_value());
        CHECK(err->kind == ErrorKind::NotSupported);
    };
    notSupported(method::openWrite, encodePayload(OpenWrite{.path = "/iPhone/new.txt"}));
    notSupported(method::openWrite,
                 encodePayload(OpenWrite{.path = "/iPhone/a.txt", .resumeAt = 0}));
    notSupported(method::writeChunk,
                 encodePayload(WriteChunk{.handle = 1, .data = QByteArray("x")}));
    notSupported(method::commitWrite, encodePayload(Handle{.handle = 1}));
    notSupported(method::abortWrite, encodePayload(Handle{.handle = 1}));
    notSupported(method::remove, encodePayload(Delete{.path = "/iPhone/a.txt"}));
    notSupported(method::remove, encodePayload(Delete{.path = "/iPhone", .isDirectory = true}));
    notSupported(method::makeDirectory, encodePayload(Path{.path = "/iPhone/NewDir"}));
    notSupported(method::rename,
                 encodePayload(Rename{.path = "/iPhone/a.txt", .newPath = "/iPhone/b.txt", .copy = false}));
    notSupported(method::rename,
                 encodePayload(Rename{.path = "/iPhone/a.txt", .newPath = "/iPhone/b.txt", .copy = true}));
    notSupported(method::probe, encodePayload(Path{.path = "/iPhone/a.txt"}));

    // Read path still works after the rejected mutations (server state not poisoned).
    int next = id;
    CHECK(readWholeFile(client, next, "/iPhone/a.txt", 0) == QByteArray("a"));
    CHECK(client.finish() == 0);
}

TEST_CASE("Real iPhone binary: fake-PATH list/stat/openRead/readChunk/closeRead round trip",
          "[wire][adversarial][bundle]") {
    REQUIRE(std::filesystem::is_regular_file(kBundleExe));
    RealPluginEnv env;
    PipeTestClient client;
    client.launchProcess(kBundleExe.string(), env.childEnv());

    const Hello hello = client.sendHello();
    CHECK(hello.sdkVersion == 2);
    REQUIRE(hello.fileSystemCapabilities.has_value());
    CHECK(*hello.fileSystemCapabilities == 0);

    // Duplicate display names disambiguated deterministically.
    const auto root = listPath(client, 2, "/");
    REQUIRE_FALSE(root.error.has_value());
    CHECK(root.names == std::vector<std::string>{"iPhone (00008110)", "iPhone (00008120)"});

    // Files literally named like error markers list without false disconnects; symlink hidden.
    const auto docs = listPath(client, 3, "/iPhone (00008120)/Docs");
    REQUIRE_FALSE(docs.error.has_value());
    CHECK(docs.names ==
          std::vector<std::string>{"[disconnected]", "No device found.txt", "notes.txt"});

    client.sendRequest(4, method::stat, Path{.path = "/iPhone (00008120)/Docs/No device found.txt"});
    const auto statResp = client.readResponse(std::chrono::seconds{10});
    REQUIRE(statResp.has_value());
    REQUIRE_FALSE(statResp->error.has_value());
    const auto statEntry = decodePayload<Entry>(*statResp->payload);
    REQUIRE(statEntry.has_value());
    CHECK(statEntry->size == 25);
    CHECK_FALSE(statEntry->isDirectory);

    int next = 5;
    CHECK(readWholeFile(client, next, "/iPhone (00008120)/Docs/[disconnected]", 0) ==
          QByteArray("[disconnected]\n"));

    // Staging lived strictly under $XDG_CACHE_HOME/tc4linux-sample-iphone (never /tmp) and the
    // payload was unlinked immediately: zero residual files on disk.
    const std::string dest = readFileText(env.log / "get-dest");
    INFO("staged at " << dest);
    CHECK(dest.starts_with((env.stagingRoot / "tc4-iphone-").string()));
    CHECK(dest.ends_with("/payload\n"));
    CHECK(countEntries(env.stagingRoot) == 0);

    // Child afcclient had /dev/null stdin and no inherited pipe/socket beyond stdout/stderr
    // (the plugin's own stdin/stdout wire pipes never leak into the subprocess).
    CHECK(readFileText(env.log / "stdin-target") == "/dev/null\n");
    {
        std::istringstream fds(readFileText(env.log / "fds"));
        std::string line;
        std::string leaked;
        int checked = 0;
        while (std::getline(fds, line)) {
            const auto arrow = line.find(" -> ");
            if (arrow == std::string::npos) {
                continue;
            }
            const auto space = line.rfind(' ', arrow - 1);
            const int fd = std::stoi(line.substr(space + 1, arrow - space - 1));
            const std::string target = line.substr(arrow + 4);
            ++checked;
            if (fd >= 3 && (target.starts_with("pipe:") || target.starts_with("socket:"))) {
                leaked += line + "\n";
            }
        }
        CHECK(checked >= 3);
        CHECK(leaked == "");
    }

    CHECK(readWholeFile(client, next, "/iPhone (00008120)/Docs/No device found.txt", 9) ==
          QByteArray("No device found\n"));
    CHECK(readWholeFile(client, next, "/iPhone (00008110)/Docs/notes.txt", 0) ==
          QByteArray("notes\n"));
    CHECK(countEntries(env.stagingRoot) == 0);

    // fs.list on a regular file is refused cleanly.
    const auto onFile = listPath(client, 100, "/iPhone (00008120)/Docs/notes.txt");
    REQUIRE(onFile.error.has_value());
    CHECK(onFile.error->kind == ErrorKind::Failed);
    CHECK(onFile.error->detail.find("Not a directory") != std::string::npos);
    CHECK(onFile.payloadFrames == 0);

    // WIFSIGNALED mid-listing: disconnect error, zero partial entries emitted.
    const auto crash = listPath(client, 101, "/iPhone (00008120)/Crash");
    REQUIRE(crash.error.has_value());
    CHECK(crash.error->kind == ErrorKind::Failed);
    CHECK(crash.error->detail.find("disconnected") != std::string::npos);
    CHECK(crash.payloadFrames == 0);
    CHECK(crash.names.empty());

    // Symlink and traversal refused.
    auto err = expectError(client, 102, method::stat,
                           encodePayload(Path{.path = "/iPhone (00008120)/Docs/escape"}));
    REQUIRE(err.has_value());
    CHECK(err->kind == ErrorKind::NotFound);
    std::optional<ErrorPayload> openErr;
    next = 103;
    CHECK(readWholeFile(client, next, "/iPhone (00008120)/Docs/escape", 0, &openErr).isEmpty());
    REQUIRE(openErr.has_value());
    CHECK(openErr->kind == ErrorKind::NotFound);
    const auto traversal = listPath(client, 110, "/iPhone (00008120)/Docs/../../etc");
    REQUIRE(traversal.error.has_value());
    CHECK(traversal.error->kind == ErrorKind::NotFound);
    err = expectError(client, 111, method::stat,
                      encodePayload(Path{.path = std::string("/iPhone (00008120)/a\0b", 22)}));
    REQUIRE(err.has_value());

    // Unplugged device -> NotFound for its subtree.
    const auto gone = listPath(client, 112, "/Ghost iPhone/Docs");
    REQUIRE(gone.error.has_value());
    CHECK(gone.error->kind == ErrorKind::NotFound);

    CHECK(client.finish() == 0);
    CHECK(countEntries(env.stagingRoot) == 0);
}

TEST_CASE("Real iPhone binary: cancel kills afcclient group, one final Cancelled, and a concurrent "
          "instance sweep spares the active staging dir",
          "[wire][adversarial][bundle][staging]") {
    REQUIRE(std::filesystem::is_regular_file(kBundleExe));
    RealPluginEnv env;

    PipeTestClient first;
    first.launchProcess(kBundleExe.string(), env.childEnv());
    static_cast<void>(first.sendHello());

    constexpr int kOpenId = 7;
    first.sendRequest(kOpenId, method::openRead,
                      OpenRead{.path = "/iPhone (00008110)/Slow/big.bin", .offset = 0});
    const auto pidFile = env.log / "grandchild.pid";
    REQUIRE(waitForNonEmptyFile(pidFile, std::chrono::seconds{10}));
    const pid_t grandchild = std::stoi(readFileText(pidFile));

    const std::string dest = readFileText(env.log / "get-dest");
    const std::filesystem::path activeDir =
        std::filesystem::path(dest.substr(0, dest.size() - 1)).parent_path();
    REQUIRE(activeDir.parent_path() == env.stagingRoot);
    REQUIRE(std::filesystem::exists(activeDir / ".lock"));

    // Abandoned staging dir from a dead run (unlocked .lock + leftover payload).
    const auto deadDir = env.stagingRoot / "tc4-iphone-deadrun";
    std::filesystem::create_directory(deadDir);
    {
        std::ofstream lock(deadDir / ".lock");
        std::ofstream payload(deadDir / "payload");
        payload << "leftover from SIGKILLed run";
    }

    // A second, concurrent plugin instance starts; its first fs request runs the startup sweep.
    {
        PipeTestClient second;
        second.launchProcess(kBundleExe.string(), env.childEnv());
        static_cast<void>(second.sendHello());
        second.sendRequest(2, method::stat, Path{.path = "/"});
        const auto resp = second.readResponse(std::chrono::seconds{10});
        REQUIRE(resp.has_value());
        CHECK_FALSE(resp->error.has_value());
        CHECK(second.finish() == 0);
    }
    CHECK_FALSE(std::filesystem::exists(deadDir));
    CHECK(std::filesystem::exists(activeDir));
    CHECK(std::filesystem::exists(activeDir / "payload"));
    // An in-process sweep is equally unable to touch the flock-held directory.
    CHECK(sweepStaleStagingDirs(env.stagingRoot) == 0);
    CHECK(std::filesystem::exists(activeDir / "payload"));
    CHECK_FALSE(processIsGone(grandchild));

    // Cancel the in-flight download.
    const auto cancelAt = std::chrono::steady_clock::now();
    first.sendRequest(kOpenId + 1, method::cancel, Cancel{.id = kOpenId});
    std::vector<Response> frames = first.readAllFor(kOpenId, std::chrono::seconds{10});
    const auto cancelLatency = std::chrono::steady_clock::now() - cancelAt;
    REQUIRE_FALSE(frames.empty());
    int terminal = 0;
    for (const auto &frame : frames) {
        if (frame.isFinal || frame.error) {
            ++terminal;
        }
    }
    CHECK(terminal == 1);
    REQUIRE(frames.back().error.has_value());
    CHECK(frames.back().error->kind == ErrorKind::Cancelled);
    CHECK(cancelLatency < std::chrono::seconds{3});
    // No stray frame for the cancelled id afterwards.
    const auto stray = first.readResponse(std::chrono::milliseconds{300});
    CHECK_FALSE(stray.has_value());

    CHECK(waitProcessGone(grandchild, std::chrono::seconds{3}));
    CHECK_FALSE(std::filesystem::exists(activeDir));
    CHECK(countEntries(env.stagingRoot) == 0);
    CHECK(first.finish() == 0);
}
