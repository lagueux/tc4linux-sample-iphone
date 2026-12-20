#include "staging.hpp"

#include <tc4/pluginsdk/wire.hpp>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace tc4::sample::iphone {
namespace {

constexpr const char *kStagingAppDir = "tc4linux-sample-iphone";
constexpr std::string_view kTransferDirPrefix = "tc4-iphone-";
constexpr const char *kLockFileName = ".lock";
constexpr const char *kPayloadFileName = "payload";

std::optional<std::string> defaultEnvLookup(const char *name) {
    const char *value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return std::nullopt;
    }
    return std::string(value);
}

bool isAbsoluteNonEmpty(const std::optional<std::string> &value) noexcept {
    return value.has_value() && !value->empty() && value->front() == '/';
}

std::string formatErrno(std::string_view action, int err) {
    return std::string(action) + ": " + std::strerror(err);
}

void removeDirectoryContents(int entryDirFd) noexcept {
    const int dupFd = ::dup(entryDirFd);
    if (dupFd < 0) {
        return;
    }
    DIR *dir = ::fdopendir(dupFd);
    if (dir == nullptr) {
        ::close(dupFd);
        return;
    }
    while (const dirent *ent = ::readdir(dir)) {
        const std::string_view name(ent->d_name);
        if (name == "." || name == "..") {
            continue;
        }
        struct stat childSt {};
        if (::fstatat(entryDirFd, ent->d_name, &childSt, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        if (S_ISDIR(childSt.st_mode)) {
            static_cast<void>(::unlinkat(entryDirFd, ent->d_name, AT_REMOVEDIR));
        } else {
            static_cast<void>(::unlinkat(entryDirFd, ent->d_name, 0));
        }
    }
    ::closedir(dir);
}

} // namespace

std::optional<std::uint64_t>
PosixDiskSpaceChecker::availableBytes(const std::filesystem::path &directory) const {
    struct statvfs sv {};
    if (::statvfs(directory.c_str(), &sv) != 0) {
        return std::nullopt;
    }
    const auto availBlocks = static_cast<std::uint64_t>(sv.f_bavail);
    const auto blockSize = static_cast<std::uint64_t>(sv.f_frsize > 0 ? sv.f_frsize : sv.f_bsize);
    if (blockSize == 0) {
        return std::nullopt;
    }
    if (availBlocks > std::numeric_limits<std::uint64_t>::max() / blockSize) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return availBlocks * blockSize;
}

std::filesystem::path
resolveStagingRoot(const std::function<std::optional<std::string>(const char *)> &envLookup) {
    const auto lookup = envLookup ? envLookup : defaultEnvLookup;
    if (const auto xdg = lookup("XDG_CACHE_HOME"); isAbsoluteNonEmpty(xdg)) {
        return std::filesystem::path(*xdg) / kStagingAppDir;
    }
    if (const auto home = lookup("HOME"); isAbsoluteNonEmpty(home)) {
        return std::filesystem::path(*home) / ".cache" / kStagingAppDir;
    }
    return std::filesystem::path("/var/tmp") /
           (std::string(kStagingAppDir) + "-" + std::to_string(::getuid()));
}

void ensureStagingRoot(const std::filesystem::path &root) {
    std::error_code ec;
    const std::filesystem::path parent = root.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            throw tc4::pluginsdk::PluginError(
                tc4::pluginsdk::ErrorKind::Failed,
                "Failed to create staging parent directory '" + parent.string() +
                    "': " + ec.message());
        }
    }

    if (::mkdir(root.c_str(), 0700) != 0 && errno != EEXIST) {
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            formatErrno("Failed to create staging directory '" + root.string() + "'", errno));
    }

    struct stat st {};
    if (::lstat(root.c_str(), &st) != 0) {
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            formatErrno("Failed to inspect staging directory '" + root.string() + "'", errno));
    }
    if (!S_ISDIR(st.st_mode)) {
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            "Staging path '" + root.string() + "' is not a real directory.");
    }
    if (st.st_uid != ::getuid()) {
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            "Staging directory '" + root.string() + "' is not owned by the current user.");
    }
    if ((st.st_mode & 0777U) != 0700U) {
        static_cast<void>(::chmod(root.c_str(), 0700));
    }
}

void verifyStagingSpace(const std::filesystem::path &stagingRoot,
                        std::uint64_t expectedBytes,
                        const DiskSpaceChecker &checker,
                        std::uint64_t safetyMarginBytes) {
    const auto available = checker.availableBytes(stagingRoot);
    if (!available) {
        return; // Best-effort if statvfs is unavailable on a synthetic filesystem.
    }

    const std::uint64_t required =
        (expectedBytes > std::numeric_limits<std::uint64_t>::max() - safetyMarginBytes)
            ? std::numeric_limits<std::uint64_t>::max()
            : (expectedBytes + safetyMarginBytes);
    if (*available < required) {
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            "Insufficient disk space in '" + stagingRoot.string() + "' to stage transfer: need " +
                std::to_string(required) + " bytes (including safety margin), only " +
                std::to_string(*available) + " bytes available.");
    }
}

std::size_t sweepStaleStagingDirs(const std::filesystem::path &stagingRoot,
                                  std::chrono::seconds unlockedDirMaxAge,
                                  std::chrono::system_clock::time_point now) {
    const int rootFd = ::open(stagingRoot.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rootFd < 0) {
        return 0;
    }

    struct stat rootSt {};
    if (::fstat(rootFd, &rootSt) != 0 || !S_ISDIR(rootSt.st_mode) || rootSt.st_uid != ::getuid()) {
        ::close(rootFd);
        return 0;
    }

    const int iterFd = ::dup(rootFd);
    if (iterFd < 0) {
        ::close(rootFd);
        return 0;
    }
    DIR *dir = ::fdopendir(iterFd);
    if (dir == nullptr) {
        ::close(iterFd);
        ::close(rootFd);
        return 0;
    }

    std::size_t swept = 0;
    const auto nowSeconds =
        std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

    while (const dirent *ent = ::readdir(dir)) {
        const std::string_view name(ent->d_name);
        if (!name.starts_with(kTransferDirPrefix)) {
            continue;
        }

        struct stat entrySt {};
        if (::fstatat(rootFd, ent->d_name, &entrySt, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISDIR(entrySt.st_mode) || entrySt.st_uid != ::getuid()) {
            continue;
        }

        const int entryFd =
            ::openat(rootFd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (entryFd < 0) {
            continue;
        }

        // First guard: acquire a non-blocking flock on the directory fd itself so a sibling
        // StagingSession between `.lock` creation and `flock(lockFd_)` is never swept.
        if (::flock(entryFd, LOCK_EX | LOCK_NB) != 0) {
            ::close(entryFd);
            continue;
        }

        bool canSweep = false;
        const int lockFd = ::openat(entryFd, kLockFileName, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
        if (lockFd >= 0) {
            if (::flock(lockFd, LOCK_EX | LOCK_NB) == 0) {
                canSweep = true;
            }
        } else if (errno == ENOENT) {
            // No lock file: only sweep once older than unlockedDirMaxAge (default 24h) so a
            // sibling process mid-creation is never disturbed.
            const auto ageSeconds = nowSeconds - static_cast<std::int64_t>(entrySt.st_mtime);
            if (ageSeconds >= unlockedDirMaxAge.count()) {
                canSweep = true;
            }
        }

        if (canSweep) {
            removeDirectoryContents(entryFd);
            if (lockFd >= 0) {
                ::close(lockFd);
            }
            ::close(entryFd);
            if (::unlinkat(rootFd, ent->d_name, AT_REMOVEDIR) == 0) {
                ++swept;
            }
        } else {
            if (lockFd >= 0) {
                ::close(lockFd);
            }
            ::close(entryFd);
        }
    }

    ::closedir(dir);
    ::close(rootFd);
    return swept;
}

StagingSession::StagingSession(const std::filesystem::path &stagingRoot) {
    ensureStagingRoot(stagingRoot);

    const std::string tmplStr = (stagingRoot / "tc4-iphone-XXXXXX").string();
    std::vector<char> tmpl(tmplStr.begin(), tmplStr.end());
    tmpl.push_back('\0');
    if (::mkdtemp(tmpl.data()) == nullptr) {
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            formatErrno("Failed to create temporary staging directory", errno));
    }
    dirPath_ = std::filesystem::path(tmpl.data());

    dirFd_ = ::open(dirPath_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirFd_ < 0 || ::flock(dirFd_, LOCK_EX) != 0) {
        const int err = errno;
        if (dirFd_ >= 0) {
            ::close(dirFd_);
            dirFd_ = -1;
        }
        static_cast<void>(::rmdir(dirPath_.c_str()));
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            formatErrno("Failed to open and lock staging directory", err));
    }

    lockFd_ = ::openat(dirFd_, kLockFileName, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lockFd_ < 0 || ::flock(lockFd_, LOCK_EX) != 0) {
        const int err = errno;
        cleanupBestEffort();
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            formatErrno("Failed to lock staging directory", err));
    }
}

StagingSession::~StagingSession() {
    if (!finalized_) {
        cleanupBestEffort();
    }
}

std::optional<std::int64_t> StagingSession::currentPayloadBytes() const noexcept {
    if (dirFd_ < 0 || finalized_) {
        return std::nullopt;
    }
    struct stat st {};
    if (::fstatat(dirFd_, kPayloadFileName, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(st.st_mode)) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(st.st_size);
}

int StagingSession::finalizeAndOpenReadOnly(std::optional<std::uint64_t> expectedSize) {
    if (dirFd_ < 0 || finalized_) {
        throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Failed,
                                          "Staging session is no longer active.");
    }

    const int payloadFd = ::openat(dirFd_, kPayloadFileName, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (payloadFd < 0) {
        const int err = errno;
        cleanupBestEffort();
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            formatErrno("Downloaded file could not be opened", err));
    }

    struct stat st {};
    if (::fstat(payloadFd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(payloadFd);
        cleanupBestEffort();
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            "Downloaded payload is not a regular file.");
    }

    if (expectedSize.has_value()) {
        const auto actualSize = static_cast<std::uint64_t>(st.st_size);
        if (actualSize != *expectedSize) {
            ::close(payloadFd);
            cleanupBestEffort();
            throw tc4::pluginsdk::PluginError(
                tc4::pluginsdk::ErrorKind::Failed,
                "The file changed on the device during transfer (expected " +
                    std::to_string(*expectedSize) + " bytes, received " +
                    std::to_string(actualSize) + " bytes).");
        }
    }

    // Immediately unlink payload and lock file and remove the staging directory while keeping
    // the open fd alive so zero bytes persist on disk even if this process is SIGKILLed.
    cleanupBestEffort();
    finalized_ = true;
    return payloadFd;
}

void StagingSession::cleanupBestEffort() noexcept {
    if (dirFd_ >= 0) {
        static_cast<void>(::unlinkat(dirFd_, kPayloadFileName, 0));
        static_cast<void>(::unlinkat(dirFd_, kLockFileName, 0));
    }
    if (lockFd_ >= 0) {
        ::close(lockFd_);
        lockFd_ = -1;
    }
    if (dirFd_ >= 0) {
        ::close(dirFd_);
        dirFd_ = -1;
    }
    if (!dirPath_.empty()) {
        static_cast<void>(::rmdir(dirPath_.c_str()));
    }
}

} // namespace tc4::sample::iphone
