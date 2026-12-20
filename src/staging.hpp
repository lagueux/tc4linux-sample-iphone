#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace tc4::sample::iphone {

inline constexpr std::uint64_t kStagingSafetyMarginBytes = std::uint64_t{16} << 20U; // 16 MiB
inline constexpr auto kStaleUnlockedDirMaxAge = std::chrono::hours{24};

// Injectable seam for checking available disk space (statvfs in production, mockable in tests).
class DiskSpaceChecker {
  public:
    virtual ~DiskSpaceChecker() = default;
    [[nodiscard]] virtual std::optional<std::uint64_t>
    availableBytes(const std::filesystem::path &directory) const = 0;
};

class PosixDiskSpaceChecker final : public DiskSpaceChecker {
  public:
    [[nodiscard]] std::optional<std::uint64_t>
    availableBytes(const std::filesystem::path &directory) const override;
};

// Resolves a disk-backed staging directory (never RAM-backed /tmp):
// 1. $XDG_CACHE_HOME/tc4linux-sample-iphone (if set & absolute)
// 2. $HOME/.cache/tc4linux-sample-iphone (if set & absolute)
// 3. /var/tmp/tc4linux-sample-iphone-<uid>
[[nodiscard]] std::filesystem::path
resolveStagingRoot(const std::function<std::optional<std::string>(const char *)> &envLookup = {});

// Ensures `root` (and missing parent directories) exist as a real 0700 directory owned by getuid().
void ensureStagingRoot(const std::filesystem::path &root);

// Checks available space against `expectedBytes + safetyMargin` (overflow-safe).
// Throws tc4::pluginsdk::PluginError(Failed) if space is insufficient.
void verifyStagingSpace(const std::filesystem::path &stagingRoot,
                        std::uint64_t expectedBytes,
                        const DiskSpaceChecker &checker,
                        std::uint64_t safetyMarginBytes = kStagingSafetyMarginBytes);

// Startup sweep of stale `tc4-iphone-*` directories owned by getuid() using openat/unlinkat/flock.
// Never removes directories actively held by flock(LOCK_EX) in another live instance.
// Returns the number of stale directories removed.
std::size_t sweepStaleStagingDirs(
    const std::filesystem::path &stagingRoot,
    std::chrono::seconds unlockedDirMaxAge = kStaleUnlockedDirMaxAge,
    std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

// Per-transfer 0700 staging directory guarded by flock(LOCK_EX) on `.lock`.
// Guarantees zero leftover files on cancel, error, destruction, or after finalizeAndOpenReadOnly().
class StagingSession {
  public:
    explicit StagingSession(const std::filesystem::path &stagingRoot);
    ~StagingSession();

    StagingSession(const StagingSession &) = delete;
    StagingSession &operator=(const StagingSession &) = delete;
    StagingSession(StagingSession &&) = delete;
    StagingSession &operator=(StagingSession &&) = delete;

    [[nodiscard]] const std::filesystem::path &directory() const noexcept { return dirPath_; }
    [[nodiscard]] std::filesystem::path payloadPath() const { return dirPath_ / "payload"; }

    // Current on-disk size of `payload` (0 if not created yet) for progress reporting.
    [[nodiscard]] std::optional<std::int64_t> currentPayloadBytes() const noexcept;

    // Opens `payload` read-only (`O_RDONLY | O_CLOEXEC | O_NOFOLLOW`), verifies `S_ISREG` and
    // exact `expectedSize` (if provided), then immediately unlinks `payload` and `.lock` and
    // removes the staging directory so zero bytes remain on disk even after SIGKILL.
    // Returns owned open fd.
    [[nodiscard]] int finalizeAndOpenReadOnly(std::optional<std::uint64_t> expectedSize);

  private:
    void cleanupBestEffort() noexcept;

    std::filesystem::path dirPath_;
    int dirFd_ = -1;
    int lockFd_ = -1;
    bool finalized_ = false;
};

} // namespace tc4::sample::iphone
