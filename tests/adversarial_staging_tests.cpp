// Adversarial staging tests: real-environment XDG resolution, statvfs/overflow checks, symlinked
// staging roots, and cross-process flock sweep safety (second process holds the lock).
#include "fake_afc_source.hpp"
#include "fake_cli_tools.hpp"
#include "iphone_file_system.hpp"
#include "staging.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace tc4::sample::iphone;
using namespace tc4::sample::iphone::testutil;

TEST_CASE("resolveStagingRoot reads the real environment: XDG, relative XDG ignored, never /tmp",
          "[staging][adversarial]") {
    ScopedTempDir tmp;
    {
        const ScopedEnv xdg("XDG_CACHE_HOME", (tmp.path / "xdg").string());
        const ScopedEnv home("HOME", (tmp.path / "home").string());
        CHECK(resolveStagingRoot() == tmp.path / "xdg" / "tc4linux-sample-iphone");
    }
    {
        const ScopedEnv xdg("XDG_CACHE_HOME", std::string("relative/cache"));
        const ScopedEnv home("HOME", (tmp.path / "home").string());
        CHECK(resolveStagingRoot() == tmp.path / "home" / ".cache" / "tc4linux-sample-iphone");
    }
    {
        const ScopedEnv xdg("XDG_CACHE_HOME", std::string());
        const ScopedEnv home("HOME", std::nullopt);
        const auto root = resolveStagingRoot();
        CHECK(root.string().starts_with("/var/tmp/"));
        CHECK_FALSE(root.string().starts_with("/tmp"));
    }
}

TEST_CASE("Staging space check uses real statvfs and is overflow-safe", "[staging][adversarial]") {
    ScopedTempDir tmp;
    PosixDiskSpaceChecker checker;
    const auto avail = checker.availableBytes(tmp.path);
    REQUIRE(avail.has_value());
    CHECK(*avail > 0);
    CHECK_NOTHROW(verifyStagingSpace(tmp.path, 1, checker, 0));
    // expected + margin would overflow uint64: saturates and is rejected, never wraps to small.
    CHECK_THROWS_AS(verifyStagingSpace(tmp.path, std::numeric_limits<std::uint64_t>::max() - 1,
                                       checker, kStagingSafetyMarginBytes),
                    tc4::pluginsdk::PluginError);
    // Free space smaller than the safety margin alone is rejected even for a 0-byte file.
    FakeDiskSpaceChecker tiny(kStagingSafetyMarginBytes - 1);
    CHECK_THROWS_AS(verifyStagingSpace(tmp.path, 0, tiny), tc4::pluginsdk::PluginError);
}

TEST_CASE("ensureStagingRoot refuses a symlinked staging root", "[staging][adversarial]") {
    ScopedTempDir tmp;
    const auto elsewhere = tmp.path / "elsewhere";
    std::filesystem::create_directory(elsewhere);
    const auto root = tmp.path / "tc4linux-sample-iphone";
    std::filesystem::create_directory_symlink(elsewhere, root);
    CHECK_THROWS_AS(ensureStagingRoot(root), tc4::pluginsdk::PluginError);
    CHECK_THROWS_AS(StagingSession(root), tc4::pluginsdk::PluginError);
    CHECK(std::filesystem::is_empty(elsewhere));
}

TEST_CASE("Startup sweep spares a staging dir flock-held by ANOTHER process, then reclaims it",
          "[staging][adversarial]") {
    ScopedTempDir tmp;
    const auto root = tmp.path / "cache";
    ensureStagingRoot(root);

    const auto activeDir = root / "tc4-iphone-otherproc";
    std::filesystem::create_directory(activeDir);
    {
        std::ofstream lock(activeDir / ".lock");
        std::ofstream payload(activeDir / "payload");
        payload << "in-flight";
    }

    // Second process: flock(1) holds LOCK_EX on .lock while sleeping (no shell involved).
    const std::string lockPath = (activeDir / ".lock").string();
    std::string a0 = "flock";
    std::string a1 = "--exclusive";
    std::string a2 = lockPath;
    std::string a3 = "/bin/sleep";
    std::string a4 = "30";
    char *argv[] = {a0.data(), a1.data(), a2.data(), a3.data(), a4.data(), nullptr};
    posix_spawnattr_t attr{};
    REQUIRE(::posix_spawnattr_init(&attr) == 0);
    REQUIRE(::posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP) == 0);
    REQUIRE(::posix_spawnattr_setpgroup(&attr, 0) == 0);
    pid_t holder = -1;
    REQUIRE(::posix_spawnp(&holder, "flock", nullptr, &attr, argv, environ) == 0);
    ::posix_spawnattr_destroy(&attr);

    // Wait until the other process really holds the lock.
    bool held = false;
    for (int i = 0; i < 500 && !held; ++i) {
        const int fd = ::open(lockPath.c_str(), O_RDWR | O_CLOEXEC);
        REQUIRE(fd >= 0);
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            held = true;
        } else {
            ::flock(fd, LOCK_UN);
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        ::close(fd);
    }
    REQUIRE(held);

    CHECK(sweepStaleStagingDirs(root) == 0);
    CHECK(std::filesystem::exists(activeDir / "payload"));
    // Even with a far-future clock the locked directory is untouched.
    CHECK(sweepStaleStagingDirs(root, kStaleUnlockedDirMaxAge,
                                std::chrono::system_clock::now() + std::chrono::hours{24 * 365}) ==
          0);
    CHECK(std::filesystem::exists(activeDir / "payload"));

    // The owning process group dies (lock released by the kernel once flock(1) and its forked
    // `sleep`, which inherited the lock fd, are both gone) -> a later sweep reclaims it.
    ::kill(-holder, SIGKILL);
    int status = 0;
    ::waitpid(holder, &status, 0);
    std::size_t reclaimed = 0;
    for (int i = 0; i < 300 && reclaimed == 0; ++i) {
        reclaimed = sweepStaleStagingDirs(root);
        if (reclaimed == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
    }
    CHECK(reclaimed == 1);
    CHECK_FALSE(std::filesystem::exists(activeDir));
}
