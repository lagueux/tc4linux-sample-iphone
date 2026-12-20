#include "fake_afc_source.hpp"
#include "iphone_file_system.hpp"
#include "staging.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace tc4::sample::iphone;
using namespace tc4::sample::iphone::testutil;

TEST_CASE("resolveStagingRoot prefers XDG_CACHE_HOME, then HOME/.cache, then /var/tmp (never /tmp)",
          "[staging]") {
    const auto withXdg = resolveStagingRoot([](const char *name) -> std::optional<std::string> {
        if (std::string(name) == "XDG_CACHE_HOME") {
            return "/var/cache/custom";
        }
        if (std::string(name) == "HOME") {
            return "/home/alice";
        }
        return std::nullopt;
    });
    CHECK(withXdg == "/var/cache/custom/tc4linux-sample-iphone");

    const auto withHome = resolveStagingRoot([](const char *name) -> std::optional<std::string> {
        if (std::string(name) == "HOME") {
            return "/home/alice";
        }
        return std::nullopt;
    });
    CHECK(withHome == "/home/alice/.cache/tc4linux-sample-iphone");

    const auto fallback = resolveStagingRoot(
        [](const char *) -> std::optional<std::string> { return std::nullopt; });
    CHECK(fallback ==
          std::filesystem::path("/var/tmp") /
              ("tc4linux-sample-iphone-" + std::to_string(::getuid())));
    CHECK(fallback.string().rfind("/tmp/", 0) != 0);
}

TEST_CASE("ensureStagingRoot creates missing parent directories and 0700 leaf", "[staging]") {
    ScopedTempDir base;
    const auto root = base.path / "nested" / ".cache" / "tc4linux-sample-iphone";
    ensureStagingRoot(root);

    struct stat st {};
    REQUIRE(::lstat(root.c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));
    CHECK(st.st_uid == ::getuid());
    CHECK((st.st_mode & 0777U) == 0700U);
}

TEST_CASE("verifyStagingSpace rejects shortfall with actionable error", "[staging]") {
    ScopedTempDir base;
    FakeDiskSpaceChecker tight(1000);
    CHECK_THROWS_AS(verifyStagingSpace(base.path, 500, tight, /*safetyMarginBytes=*/600),
                    tc4::pluginsdk::PluginError);

    FakeDiskSpaceChecker ample(2000);
    CHECK_NOTHROW(verifyStagingSpace(base.path, 500, ample, /*safetyMarginBytes=*/600));
}

TEST_CASE("StagingSession unlinks payload and removes dir immediately on finalize while fd stays readable",
          "[staging]") {
    ScopedTempDir base;
    const auto root = base.path / "cache";

    int fd = -1;
    std::filesystem::path sessionDir;
    std::filesystem::path payloadFile;
    {
        StagingSession session(root);
        sessionDir = session.directory();
        payloadFile = session.payloadPath();
        {
            std::ofstream out(payloadFile, std::ios::binary);
            out << "hello unlinked world";
        }
        CHECK(session.currentPayloadBytes() == 20);
        fd = session.finalizeAndOpenReadOnly(20);
    }

    // Zero files and zero session directory remain on disk even while stream is open!
    CHECK_FALSE(std::filesystem::exists(payloadFile));
    CHECK_FALSE(std::filesystem::exists(sessionDir));

    LocalFileReadStream stream(fd, 0);
    tc4::pluginsdk::NoHostServices services;
    CHECK(drainStream(stream, services, 5) == QByteArray("hello unlinked world"));
    stream.close();
}

TEST_CASE("StagingSession rejects size mismatch cleanly and removes staged files", "[staging]") {
    ScopedTempDir base;
    const auto root = base.path / "cache";

    std::filesystem::path sessionDir;
    {
        StagingSession session(root);
        sessionDir = session.directory();
        std::ofstream out(session.payloadPath(), std::ios::binary);
        out << "short";
        out.close();

        try {
            static_cast<void>(session.finalizeAndOpenReadOnly(999));
            FAIL("Expected size mismatch error");
        } catch (const tc4::pluginsdk::PluginError &err) {
            CHECK(err.kind() == tc4::pluginsdk::ErrorKind::Failed);
            CHECK(err.detail().find("changed on the device") != std::string::npos);
        }
    }
    CHECK_FALSE(std::filesystem::exists(sessionDir));
}

TEST_CASE("Startup sweep removes unlocked stale dirs but never deletes an actively locked transfer dir",
          "[staging]") {
    ScopedTempDir base;
    const auto root = base.path / "cache";
    ensureStagingRoot(root);

    // Instance 1 holds an active StagingSession with flock(LOCK_EX) on `.lock`.
    StagingSession activeSession(root);
    {
        std::ofstream out(activeSession.payloadPath(), std::ios::binary);
        out << "in-flight download";
    }

    // Stale crashed dir with an unlocked `.lock` file (simulates prior SIGKILL).
    const auto staleLocked = root / "tc4-iphone-crashed1";
    std::filesystem::create_directory(staleLocked);
    {
        std::ofstream lock(staleLocked / ".lock");
        std::ofstream payload(staleLocked / "payload");
        payload << "leftover";
    }

    // Fresh dir with NO `.lock` (simulates sibling process right after mkdtemp) -> preserved.
    const auto freshNoLock = root / "tc4-iphone-fresh001";
    std::filesystem::create_directory(freshNoLock);

    // Unrelated file in staging root -> preserved.
    const auto unrelated = root / "keep-me.txt";
    {
        std::ofstream f(unrelated);
        f << "keep";
    }

    // Instance 2 runs startup sweep concurrently while Instance 1 is active!
    const std::size_t swept = sweepStaleStagingDirs(root);
    CHECK(swept == 1);
    CHECK(std::filesystem::exists(activeSession.directory()));
    CHECK(std::filesystem::exists(activeSession.payloadPath()));
    CHECK_FALSE(std::filesystem::exists(staleLocked));
    CHECK(std::filesystem::exists(freshNoLock));
    CHECK(std::filesystem::exists(unrelated));

    // When simulated clock advances past 24h, even the lockless stale dir is swept,
    // while activeSession (still holding flock) remains untouched!
    const auto future = std::chrono::system_clock::now() + std::chrono::hours{25};
    const std::size_t sweptLater = sweepStaleStagingDirs(root, kStaleUnlockedDirMaxAge, future);
    CHECK(sweptLater == 1);
    CHECK_FALSE(std::filesystem::exists(freshNoLock));
    CHECK(std::filesystem::exists(activeSession.directory()));
}
