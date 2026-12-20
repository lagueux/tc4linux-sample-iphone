#include "afc_source.hpp"

#include <tc4/pluginsdk/wire.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace tc4::sample::iphone {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kTerminateGracePeriod = std::chrono::milliseconds{250};
constexpr auto kReapPollSlice = std::chrono::milliseconds{10};
constexpr std::size_t kDownloadStdoutCapBytes = std::size_t{1} << 20U;

std::string asciiLower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string trimWhitespace(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

bool isRegularExecutable(const std::string &path) noexcept {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    return ::access(path.c_str(), X_OK) == 0;
}

std::optional<std::string> resolveExecutableInPath(const std::string &name) {
    if (name.empty()) {
        return std::nullopt;
    }
    if (name.find('/') != std::string::npos) {
        return isRegularExecutable(name) ? std::optional<std::string>(name) : std::nullopt;
    }
    const char *pathEnv = std::getenv("PATH");
    if (pathEnv == nullptr || *pathEnv == '\0') {
        return std::nullopt;
    }
    const std::string_view pathView(pathEnv);
    std::size_t pos = 0;
    while (pos <= pathView.size()) {
        const std::size_t colon = pathView.find(':', pos);
        const std::string_view dir = (colon == std::string_view::npos)
                                         ? pathView.substr(pos)
                                         : pathView.substr(pos, colon - pos);
        if (!dir.empty()) {
            std::string candidate;
            candidate.reserve(dir.size() + 1 + name.size());
            candidate.append(dir);
            if (candidate.back() != '/') {
                candidate.push_back('/');
            }
            candidate.append(name);
            if (isRegularExecutable(candidate)) {
                return candidate;
            }
        }
        if (colon == std::string_view::npos) {
            break;
        }
        pos = colon + 1;
    }
    return std::nullopt;
}

void setNonBlocking(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        static_cast<void>(::fcntl(fd, F_SETFL, flags | O_NONBLOCK));
    }
}

void closeFd(int &fd) noexcept {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

bool drainPipe(int &fd,
               std::string &buffer,
               std::size_t capBytes,
               bool &gotBytes,
               bool &truncated) {
    std::array<char, 8192> chunk{};
    for (;;) {
        const ssize_t n = ::read(fd, chunk.data(), chunk.size());
        if (n > 0) {
            gotBytes = true;
            const auto count = static_cast<std::size_t>(n);
            if (buffer.size() < capBytes) {
                const std::size_t remaining = capBytes - buffer.size();
                const std::size_t take = std::min(count, remaining);
                buffer.append(chunk.data(), take);
                if (count > remaining) {
                    truncated = true;
                }
            } else {
                truncated = true;
            }
            continue;
        }
        if (n == 0) {
            closeFd(fd);
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;
        }
        closeFd(fd);
        return false;
    }
}

std::vector<std::string> buildChildEnvironment() {
    std::vector<std::string> env;
    if (environ != nullptr) {
        for (char **entry = environ; *entry != nullptr; ++entry) {
            const std::string_view item(*entry);
            if (item.starts_with("LC_ALL=") || item.starts_with("TZ=") ||
                item.starts_with("NO_COLOR=") || item.starts_with("TERM=")) {
                continue;
            }
            env.emplace_back(item);
        }
    }
    env.emplace_back("LC_ALL=C");
    env.emplace_back("TZ=UTC");
    env.emplace_back("NO_COLOR=1");
    env.emplace_back("TERM=dumb");
    return env;
}

std::chrono::milliseconds remainingMs(Clock::time_point deadline) noexcept {
    const auto now = Clock::now();
    if (now >= deadline) {
        return std::chrono::milliseconds{0};
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
}

void throwIfAfcError(std::string_view toolName, const ProcessResult &result) {
    if (const auto err = AFCListing::classifyError(toolName, result)) {
        throw tc4::pluginsdk::PluginError(err->kind, err->message);
    }
}

} // namespace

ProcessResult PosixProcessRunner::run(const std::string &executableName,
                                      const std::vector<std::string> &args,
                                      const ProcessOptions &options,
                                      std::stop_token stopToken) {
    ProcessResult result;
    if (stopToken.stop_requested()) {
        result.cancelled = true;
        return result;
    }

    const auto resolved = resolveExecutableInPath(executableName);
    if (!resolved) {
        result.toolNotFound = true;
        return result;
    }

    int outPipe[2]{-1, -1};
    int errPipe[2]{-1, -1};
    if (::pipe2(outPipe, O_CLOEXEC) != 0) {
        result.stderrBytes = std::string("pipe2(stdout) failed: ") + std::strerror(errno);
        return result;
    }
    if (::pipe2(errPipe, O_CLOEXEC) != 0) {
        closeFd(outPipe[0]);
        closeFd(outPipe[1]);
        result.stderrBytes = std::string("pipe2(stderr) failed: ") + std::strerror(errno);
        return result;
    }

    int wakeupFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeupFd < 0) {
        closeFd(outPipe[0]);
        closeFd(outPipe[1]);
        closeFd(errPipe[0]);
        closeFd(errPipe[1]);
        result.stderrBytes = std::string("eventfd failed: ") + std::strerror(errno);
        return result;
    }

    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attr{};
    bool actionsInit = false;
    bool attrInit = false;

    const auto cleanupSpawnMeta = [&]() {
        if (actionsInit) {
            ::posix_spawn_file_actions_destroy(&actions);
            actionsInit = false;
        }
        if (attrInit) {
            ::posix_spawnattr_destroy(&attr);
            attrInit = false;
        }
    };

    if (::posix_spawn_file_actions_init(&actions) != 0) {
        closeFd(outPipe[0]);
        closeFd(outPipe[1]);
        closeFd(errPipe[0]);
        closeFd(errPipe[1]);
        closeFd(wakeupFd);
        result.stderrBytes = "posix_spawn_file_actions_init failed";
        return result;
    }
    actionsInit = true;

    if (::posix_spawnattr_init(&attr) != 0) {
        cleanupSpawnMeta();
        closeFd(outPipe[0]);
        closeFd(outPipe[1]);
        closeFd(errPipe[0]);
        closeFd(errPipe[1]);
        closeFd(wakeupFd);
        result.stderrBytes = "posix_spawnattr_init failed";
        return result;
    }
    attrInit = true;

    // Strict fd hygiene order:
    // 1) bind STDIN to /dev/null so child can never read host wire stdin;
    // 2) dup2 capture pipes onto STDOUT and STDERR;
    // 3) close every fd >= 3 via addclosefrom_np (glibc 2.34+).
    if (::posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) != 0 ||
        ::posix_spawn_file_actions_adddup2(&actions, outPipe[1], STDOUT_FILENO) != 0 ||
        ::posix_spawn_file_actions_adddup2(&actions, errPipe[1], STDERR_FILENO) != 0 ||
        ::posix_spawn_file_actions_addclosefrom_np(&actions, 3) != 0) {
        cleanupSpawnMeta();
        closeFd(outPipe[0]);
        closeFd(outPipe[1]);
        closeFd(errPipe[0]);
        closeFd(errPipe[1]);
        closeFd(wakeupFd);
        result.stderrBytes = "posix_spawn_file_actions configuration failed";
        return result;
    }

    if (::posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP) != 0 ||
        ::posix_spawnattr_setpgroup(&attr, 0) != 0) {
        cleanupSpawnMeta();
        closeFd(outPipe[0]);
        closeFd(outPipe[1]);
        closeFd(errPipe[0]);
        closeFd(errPipe[1]);
        closeFd(wakeupFd);
        result.stderrBytes = "posix_spawnattr process-group configuration failed";
        return result;
    }

    std::vector<std::string> argvStorage;
    argvStorage.reserve(args.size() + 1);
    argvStorage.push_back(*resolved);
    for (const auto &arg : args) {
        argvStorage.push_back(arg);
    }
    std::vector<char *> argvPtrs;
    argvPtrs.reserve(argvStorage.size() + 1);
    for (auto &item : argvStorage) {
        argvPtrs.push_back(item.data());
    }
    argvPtrs.push_back(nullptr);

    std::vector<std::string> envStorage = buildChildEnvironment();
    std::vector<char *> envPtrs;
    envPtrs.reserve(envStorage.size() + 1);
    for (auto &item : envStorage) {
        envPtrs.push_back(item.data());
    }
    envPtrs.push_back(nullptr);

    pid_t childPid = -1;
    const int spawnRc = ::posix_spawn(
        &childPid, resolved->c_str(), &actions, &attr, argvPtrs.data(), envPtrs.data());
    cleanupSpawnMeta();
    closeFd(outPipe[1]);
    closeFd(errPipe[1]);

    if (spawnRc != 0) {
        closeFd(outPipe[0]);
        closeFd(errPipe[0]);
        closeFd(wakeupFd);
        if (spawnRc == ENOENT) {
            result.toolNotFound = true;
        } else {
            result.stderrBytes = std::string("posix_spawn failed: ") + std::strerror(spawnRc);
        }
        return result;
    }

    setNonBlocking(outPipe[0]);
    setNonBlocking(errPipe[0]);

    const auto start = Clock::now();
    const bool hasTotalTimeout = options.totalTimeout.count() > 0;
    const auto totalDeadline = start + options.totalTimeout;
    auto lastActivity = start;

    {
        // Destroy stop_callback before closing wakeupFd to avoid use-after-close under TSan.
        std::stop_callback stopCallback(stopToken, [wakeupFd]() noexcept {
            const std::uint64_t one = 1;
            const ssize_t written = ::write(wakeupFd, &one, sizeof(one));
            static_cast<void>(written);
        });

        while (outPipe[0] >= 0 || errPipe[0] >= 0) {
            if (stopToken.stop_requested()) {
                result.cancelled = true;
                break;
            }
            const auto now = Clock::now();
            std::optional<Clock::time_point> nextDeadline = std::nullopt;
            if (hasTotalTimeout) {
                if (now >= totalDeadline) {
                    result.timedOut = true;
                    break;
                }
                nextDeadline = totalDeadline;
            }
            if (options.inactivityTimeout.has_value()) {
                const auto inactivityDeadline = lastActivity + *options.inactivityTimeout;
                if (now >= inactivityDeadline) {
                    result.timedOut = true;
                    break;
                }
                if (!nextDeadline.has_value() || inactivityDeadline < *nextDeadline) {
                    nextDeadline = inactivityDeadline;
                }
            }

            std::array<pollfd, 3> pfds{};
            nfds_t nfds = 0;
            const int outIdx = (outPipe[0] >= 0) ? static_cast<int>(nfds) : -1;
            if (outPipe[0] >= 0) {
                pfds[nfds++] = pollfd{.fd = outPipe[0], .events = POLLIN, .revents = 0};
            }
            const int errIdx = (errPipe[0] >= 0) ? static_cast<int>(nfds) : -1;
            if (errPipe[0] >= 0) {
                pfds[nfds++] = pollfd{.fd = errPipe[0], .events = POLLIN, .revents = 0};
            }
            const int wakeIdx = static_cast<int>(nfds);
            pfds[nfds++] = pollfd{.fd = wakeupFd, .events = POLLIN, .revents = 0};

            int pollTimeout = 60'000;
            if (nextDeadline.has_value()) {
                const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    *nextDeadline - now);
                pollTimeout = static_cast<int>(std::clamp<std::int64_t>(waitMs.count(), 1, 60'000));
            }
            const int ready = ::poll(pfds.data(), nfds, pollTimeout);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (ready == 0) {
                continue;
            }

            if ((pfds[static_cast<std::size_t>(wakeIdx)].revents & POLLIN) != 0) {
                std::uint64_t val = 0;
                const ssize_t drained = ::read(wakeupFd, &val, sizeof(val));
                static_cast<void>(drained);
                result.cancelled = true;
                break;
            }

            bool gotBytes = false;
            bool stderrTruncated = false;
            if (outIdx >= 0 &&
                (pfds[static_cast<std::size_t>(outIdx)].revents & (POLLIN | POLLHUP | POLLERR)) !=
                    0) {
                static_cast<void>(drainPipe(outPipe[0],
                                            result.stdoutBytes,
                                            options.maxOutputBytes,
                                            gotBytes,
                                            result.truncated));
            }
            if (errIdx >= 0 &&
                (pfds[static_cast<std::size_t>(errIdx)].revents & (POLLIN | POLLHUP | POLLERR)) !=
                    0) {
                static_cast<void>(drainPipe(errPipe[0],
                                            result.stderrBytes,
                                            options.maxOutputBytes,
                                            gotBytes,
                                            stderrTruncated));
            }
            static_cast<void>(stderrTruncated);
            if (gotBytes) {
                lastActivity = Clock::now();
            }
        }
    }

    closeFd(outPipe[0]);
    closeFd(errPipe[0]);
    closeFd(wakeupFd);

    int status = 0;
    bool reaped = false;
    if (result.cancelled || result.timedOut) {
        static_cast<void>(::kill(-childPid, SIGTERM));
        const auto killDeadline = Clock::now() + kTerminateGracePeriod;
        while (Clock::now() < killDeadline) {
            const pid_t w = ::waitpid(childPid, &status, WNOHANG);
            if (w == childPid) {
                reaped = true;
                break;
            }
            if (w < 0 && errno != EINTR) {
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(kReapPollSlice);
        }
        if (!reaped) {
            static_cast<void>(::kill(-childPid, SIGKILL));
        }
    }

    while (!reaped) {
        const pid_t w = ::waitpid(childPid, &status, 0);
        if (w == childPid) {
            reaped = true;
        } else if (w < 0 && errno != EINTR) {
            reaped = true;
        }
    }

    if (WIFEXITED(status)) {
        result.exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.signaled = true;
        result.termSignal = WTERMSIG(status);
        result.exitCode = 128 + result.termSignal;
    }

    return result;
}

std::optional<DeviceItem> AFCSource::statItem(const std::string &deviceName,
                                              const std::string &innerPath,
                                              std::stop_token stopToken) {
    const auto [parent, leaf] = DevicePath::parentAndLeaf(innerPath);
    const auto entries = items(deviceName, parent, stopToken);
    for (const auto &entry : entries) {
        if (entry.name == leaf) {
            return entry;
        }
    }
    return std::nullopt;
}

CliAFCSource::CliAFCSource(std::shared_ptr<ProcessRunner> runner, CliAfcTimeouts timeouts)
    : runner_(std::move(runner)), timeouts_(timeouts) {}

std::vector<std::string> CliAFCSource::listConnectedUdids(std::chrono::milliseconds timeout,
                                                          std::stop_token stopToken) {
    if (timeout.count() <= 0) {
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            "idevice_id timed out while communicating with the iPhone.");
    }
    const ProcessResult res = runner_->run(
        "idevice_id", {"-l"}, ProcessOptions{.totalTimeout = timeout}, stopToken);
    throwIfAfcError("idevice_id", res);

    std::vector<std::string> udids;
    std::set<std::string> seen;
    std::size_t pos = 0;
    const std::string_view text(res.stdoutBytes);
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::string_view rawLine =
            (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        const std::string candidate = trimWhitespace(rawLine);
        if (!candidate.empty() && DeviceTree::isValidUdid(candidate) &&
            seen.insert(candidate).second) {
            udids.push_back(candidate);
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return udids;
}

std::vector<ResolvedDevice>
CliAFCSource::resolveConnectedDevices(const std::vector<std::string> &udids,
                                      Clock::time_point infoDeadline,
                                      std::stop_token stopToken) {
    std::vector<DeviceDescriptor> descriptors;
    descriptors.reserve(udids.size());

    for (const auto &udid : udids) {
        if (stopToken.stop_requested()) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Cancelled, {});
        }
        const auto avail = remainingMs(infoDeadline);
        std::string rawName;
        if (avail.count() > 0) {
            const auto callTimeout = std::min(timeouts_.ideviceInfo, avail);
            const ProcessResult infoRes = runner_->run("ideviceinfo",
                                                       {"-u", udid, "-k", "DeviceName"},
                                                       ProcessOptions{.totalTimeout = callTimeout},
                                                       stopToken);
            if (infoRes.toolNotFound) {
                throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Failed,
                                                  AFCListing::missingToolMessage("ideviceinfo"));
            }
            if (infoRes.cancelled) {
                throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Cancelled, {});
            }
            if (infoRes.exitCode == 0 && !infoRes.signaled && !infoRes.timedOut) {
                rawName = trimWhitespace(infoRes.stdoutBytes);
            }
        }
        descriptors.push_back(DeviceDescriptor{.udid = udid, .rawName = std::move(rawName)});
    }

    auto resolved = DeviceTree::resolveDevices(descriptors);
    updateCache(resolved);
    return resolved;
}

std::string CliAFCSource::ensureDevicePresent(const std::string &deviceName,
                                              Clock::time_point deadline,
                                              std::chrono::milliseconds reserveForFollowUp,
                                              std::stop_token stopToken) {
    const auto idTimeout = std::min(timeouts_.ideviceId, remainingMs(deadline));
    const auto liveUdids = listConnectedUdids(idTimeout, stopToken);
    const std::set<std::string> liveSet(liveUdids.begin(), liveUdids.end());

    if (const auto cached = cachedUdid(deviceName)) {
        if (DeviceTree::isValidUdid(*cached) && liveSet.contains(*cached)) {
            return *cached;
        }
    }

    if (liveUdids.empty()) {
        updateCache({});
        throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound,
                                          deviceName + " is not connected.");
    }

    // Bound cache-miss ideviceinfo queries so the follow-up afcclient call retains its budget.
    const auto now = Clock::now();
    const auto maxInfoEnd =
        (deadline - reserveForFollowUp > now) ? (deadline - reserveForFollowUp) : now;
    const auto cappedInfoEnd = std::min(maxInfoEnd, now + timeouts_.deviceListInfoCap);

    const auto resolved = resolveConnectedDevices(liveUdids, cappedInfoEnd, stopToken);
    for (const auto &dev : resolved) {
        if (dev.displayName == deviceName && liveSet.contains(dev.udid) &&
            DeviceTree::isValidUdid(dev.udid)) {
            return dev.udid;
        }
    }

    throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound,
                                      deviceName + " is not connected.");
}

std::optional<std::string> CliAFCSource::cachedUdid(const std::string &deviceName) const {
    const std::scoped_lock lock(cacheMutex_);
    const auto found = nameToUdid_.find(deviceName);
    if (found == nameToUdid_.end()) {
        return std::nullopt;
    }
    return found->second;
}

void CliAFCSource::updateCache(const std::vector<ResolvedDevice> &resolved) {
    const std::scoped_lock lock(cacheMutex_);
    nameToUdid_.clear();
    for (const auto &dev : resolved) {
        nameToUdid_[dev.displayName] = dev.udid;
    }
}

std::vector<ResolvedDevice> CliAFCSource::devices(std::stop_token stopToken) {
    const auto udids = listConnectedUdids(timeouts_.ideviceId, stopToken);
    if (udids.empty()) {
        updateCache({});
        return {};
    }
    return resolveConnectedDevices(udids, Clock::now() + timeouts_.deviceListInfoCap, stopToken);
}

std::vector<DeviceItem> CliAFCSource::items(const std::string &deviceName,
                                            const std::string &innerPath,
                                            std::stop_token stopToken) {
    const auto prepDeadline = Clock::now() + timeouts_.ideviceId + timeouts_.deviceListInfoCap;
    const std::string udid =
        ensureDevicePresent(deviceName, prepDeadline, std::chrono::milliseconds{0}, stopToken);
    const std::string remote = DevicePath::toRemoteAfcPath(innerPath);

    // Reject list() on a regular file before running `ls -l` (afcclient ls -l <file> prints
    // the file itself instead of failing).
    if (!innerPath.empty()) {
        const ProcessResult infoRes = runner_->run("afcclient",
                                                   {"-u", udid, "--", "info", remote},
                                                   ProcessOptions{.totalTimeout = timeouts_.afcInfo},
                                                   stopToken);
        throwIfAfcError("afcclient", infoRes);
        const auto [parent, leaf] = DevicePath::parentAndLeaf(innerPath);
        static_cast<void>(parent);
        const auto item = AFCListing::parseInfoJson(infoRes.stdoutBytes, leaf);
        if (!item) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound,
                                              "/" + deviceName + "/" + innerPath);
        }
        if (!item->isFolder) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Failed,
                                              "Not a directory: /" + deviceName + "/" + innerPath);
        }
    }

    // Buffer the entire listing until afcclient exits cleanly so a mid-operation disconnect or
    // signal never leaks a partial listing to the host.
    const ProcessResult lsRes =
        runner_->run("afcclient",
                     {"-u", udid, "--", "ls", "-l", remote},
                     ProcessOptions{.totalTimeout = timeouts_.listTotal,
                                    .inactivityTimeout = timeouts_.listInactivity},
                     stopToken);
    throwIfAfcError("afcclient", lsRes);
    if (lsRes.truncated) {
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            "Directory listing exceeded the maximum output buffer size; refusing partial listing.");
    }

    std::vector<DeviceItem> parsed;
    std::size_t pos = 0;
    const std::string_view text(lsRes.stdoutBytes);
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::string_view line =
            (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        if (auto item = AFCListing::parseListingLine(line)) {
            parsed.push_back(std::move(*item));
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }

    std::ranges::sort(parsed, [](const DeviceItem &lhs, const DeviceItem &rhs) {
        const std::string lhsLower = asciiLower(lhs.name);
        const std::string rhsLower = asciiLower(rhs.name);
        if (lhsLower != rhsLower) {
            return lhsLower < rhsLower;
        }
        return lhs.name < rhs.name;
    });

    return parsed;
}

std::optional<DeviceItem> CliAFCSource::statItem(const std::string &deviceName,
                                                 const std::string &innerPath,
                                                 std::stop_token stopToken) {
    // Shared deadline strictly < 25s (default 20s) to stay safely under host's 30s fs.stat bound.
    const auto deadline = Clock::now() + timeouts_.statTotalBudget;
    const std::string udid = ensureDevicePresent(deviceName, deadline, timeouts_.afcInfo, stopToken);

    const auto rem = remainingMs(deadline);
    if (rem.count() <= 0) {
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            "afcclient timed out while communicating with the iPhone.");
    }

    const std::string remote = DevicePath::toRemoteAfcPath(innerPath);
    const ProcessResult infoRes =
        runner_->run("afcclient",
                     {"-u", udid, "--", "info", remote},
                     ProcessOptions{.totalTimeout = std::min(timeouts_.afcInfo, rem)},
                     stopToken);
    if (const auto err = AFCListing::classifyError("afcclient", infoRes)) {
        if (err->kind == tc4::pluginsdk::ErrorKind::NotFound) {
            return std::nullopt;
        }
        throw tc4::pluginsdk::PluginError(err->kind, err->message);
    }

    const auto [parent, leaf] = DevicePath::parentAndLeaf(innerPath);
    static_cast<void>(parent);
    return AFCListing::parseInfoJson(infoRes.stdoutBytes, leaf);
}

void CliAFCSource::download(const std::string &deviceName,
                            const std::string &innerPath,
                            const std::filesystem::path &localDestination,
                            std::stop_token stopToken) {
    const auto prepDeadline = Clock::now() + timeouts_.ideviceId + timeouts_.deviceListInfoCap;
    const std::string udid =
        ensureDevicePresent(deviceName, prepDeadline, std::chrono::milliseconds{0}, stopToken);
    const std::string remote = DevicePath::toRemoteAfcPath(innerPath);

    const ProcessResult getRes =
        runner_->run("afcclient",
                     {"-u", udid, "--", "get", "-f", "--", remote, localDestination.string()},
                     ProcessOptions{.totalTimeout = timeouts_.downloadTotal,
                                    .inactivityTimeout = std::nullopt,
                                    .maxOutputBytes = kDownloadStdoutCapBytes},
                     stopToken);
    throwIfAfcError("afcclient", getRes);
}

} // namespace tc4::sample::iphone
