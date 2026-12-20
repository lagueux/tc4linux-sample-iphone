#include "iphone_file_system.hpp"

#include <tc4/pluginsdk/wire.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

namespace tc4::sample::iphone {
namespace {

using Clock = std::chrono::steady_clock;

constexpr const char *kNoDeviceMessage =
    "No iPhone is reachable. Connect it with a USB cable, unlock it, and tap "
    "\"Trust This Computer\" (or run `idevicepair pair`), then open this again.";

[[noreturn]] void rethrowAsPluginError(const std::exception &ex) {
    if (const auto *pluginErr = dynamic_cast<const tc4::pluginsdk::PluginError *>(&ex)) {
        throw *pluginErr;
    }
    throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Failed, ex.what());
}

} // namespace

LocalFileReadStream::LocalFileReadStream(int ownedFd, std::uint64_t offset) : fd_(ownedFd) {
    if (fd_ < 0) {
        throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Failed,
                                          "Invalid staged file descriptor.");
    }
    if (offset > 0) {
        const auto maxOff = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
        if (offset > maxOff) {
            close();
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Failed,
                                              "Read offset exceeds platform file offset range.");
        }
        if (::lseek(fd_, static_cast<off_t>(offset), SEEK_SET) < 0) {
            const int err = errno;
            close();
            throw tc4::pluginsdk::PluginError(
                tc4::pluginsdk::ErrorKind::Failed,
                std::string("Failed to seek staged file: ") + std::strerror(err));
        }
    }
}

LocalFileReadStream::~LocalFileReadStream() {
    close();
}

QByteArray LocalFileReadStream::read(int maxBytes, tc4::pluginsdk::HostServices &services) {
    services.throwIfCancelled();
    if (fd_ < 0 || maxBytes <= 0) {
        return {};
    }
    const auto bounded =
        static_cast<std::size_t>(std::min<std::size_t>(static_cast<std::size_t>(maxBytes),
                                                       tc4::pluginsdk::kMaxChunkBytes));
    QByteArray chunk(static_cast<qsizetype>(bounded), Qt::Uninitialized);
    for (;;) {
        const ssize_t n = ::read(fd_, chunk.data(), bounded);
        if (n > 0) {
            chunk.resize(static_cast<qsizetype>(n));
            return chunk;
        }
        if (n == 0) {
            return {};
        }
        if (errno == EINTR) {
            services.throwIfCancelled();
            continue;
        }
        throw tc4::pluginsdk::PluginError(
            tc4::pluginsdk::ErrorKind::Failed,
            std::string("Failed to read staged file: ") + std::strerror(errno));
    }
}

void LocalFileReadStream::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

IPhoneFileSystem::IPhoneFileSystem(std::shared_ptr<AFCSource> source,
                                   IPhoneFileSystemOptions options)
    : source_(std::move(source)),
      options_(std::move(options)),
      stagingRoot_(options_.stagingRoot.empty() ? resolveStagingRoot() : options_.stagingRoot) {
    if (!options_.diskSpaceChecker) {
        options_.diskSpaceChecker = std::make_shared<PosixDiskSpaceChecker>();
    }
}

void IPhoneFileSystem::connect(tc4::pluginsdk::HostServices &services) {
    try {
        const std::size_t swept = sweepStaleStagingDirs(stagingRoot_);
        if (swept > 0) {
            services.log(tc4::pluginsdk::LogEvent{
                .kind = tc4::pluginsdk::LogEvent::Kind::Details,
                .message = "Cleaned up " + std::to_string(swept) +
                           " stale staging director" + (swept == 1 ? "y." : "ies."),
            });
        }
    } catch (const std::exception &ex) {
        services.log(tc4::pluginsdk::LogEvent{
            .kind = tc4::pluginsdk::LogEvent::Kind::Details,
            .message = std::string("Startup staging sweep skipped: ") + ex.what(),
        });
    }
}

void IPhoneFileSystem::list(const std::string &path,
                            const tc4::pluginsdk::EntryBatchSink &sink,
                            tc4::pluginsdk::HostServices &services) {
    try {
        services.throwIfCancelled();
        const auto parsed = DevicePath::split(path);
        if (!parsed) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound, path);
        }

        if (parsed->isRoot) {
            const auto found = source_->devices(services.stopToken());
            services.throwIfCancelled();
            if (found.empty()) {
                throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Failed,
                                                  kNoDeviceMessage);
            }
            std::vector<tc4::pluginsdk::Entry> entries;
            entries.reserve(found.size());
            for (const auto &device : found) {
                entries.push_back(tc4::pluginsdk::Entry{
                    .name = device.displayName,
                    .isDirectory = true,
                });
            }
            static_cast<void>(sink(std::move(entries)));
            return;
        }

        const auto found =
            source_->items(parsed->deviceName, parsed->innerPath, services.stopToken());
        services.throwIfCancelled();
        std::vector<tc4::pluginsdk::Entry> entries;
        entries.reserve(found.size());
        for (const auto &item : found) {
            entries.push_back(DeviceTree::toWireEntry(item));
        }
        static_cast<void>(sink(std::move(entries)));
    } catch (const std::exception &ex) {
        rethrowAsPluginError(ex);
    }
}

tc4::pluginsdk::Entry IPhoneFileSystem::stat(const std::string &path,
                                             tc4::pluginsdk::HostServices &services) {
    try {
        services.throwIfCancelled();
        const auto parsed = DevicePath::split(path);
        if (!parsed) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound, path);
        }
        if (parsed->isRoot) {
            return tc4::pluginsdk::Entry{.name = "/", .isDirectory = true};
        }
        if (parsed->innerPath.empty()) {
            return tc4::pluginsdk::Entry{.name = parsed->deviceName, .isDirectory = true};
        }

        const auto item =
            source_->statItem(parsed->deviceName, parsed->innerPath, services.stopToken());
        services.throwIfCancelled();
        if (!item) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound, path);
        }
        return DeviceTree::toWireEntry(*item);
    } catch (const std::exception &ex) {
        rethrowAsPluginError(ex);
    }
}

std::unique_ptr<tc4::pluginsdk::PluginReadStream>
IPhoneFileSystem::openRead(const std::string &path,
                           std::uint64_t offset,
                           tc4::pluginsdk::HostServices &services) {
    try {
        services.throwIfCancelled();
        const auto parsed = DevicePath::split(path);
        if (!parsed || parsed->isRoot || parsed->innerPath.empty()) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound, path);
        }

        const auto item =
            source_->statItem(parsed->deviceName, parsed->innerPath, services.stopToken());
        services.throwIfCancelled();
        if (!item) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound, path);
        }
        if (item->isFolder) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Failed,
                                              "Cannot open a directory for reading: " + path);
        }

        std::optional<std::uint64_t> expectedSize = std::nullopt;
        if (item->size.has_value() && *item->size >= 0) {
            expectedSize = static_cast<std::uint64_t>(*item->size);
        }

        ensureStagingRoot(stagingRoot_);
        if (expectedSize.has_value()) {
            verifyStagingSpace(stagingRoot_,
                               *expectedSize,
                               *options_.diskSpaceChecker,
                               options_.stagingSafetyMarginBytes);
        }

        StagingSession session(stagingRoot_);

        std::stop_source downloadStop;
        std::stop_callback hostCancelForwarder(services.stopToken(), [&downloadStop]() noexcept {
            downloadStop.request_stop();
        });

        std::mutex reporterMutex;
        std::condition_variable_any reporterCv;
        bool downloadFinished = false;
        std::atomic<bool> cancelledByReport{false};
        std::atomic<bool> stalled{false};

        const auto interval = std::max(options_.progressInterval, std::chrono::milliseconds{1});
        const auto stallTimeout = options_.downloadStallTimeout;
        const auto totalBytes = item->size;

        {
            std::jthread reporter([&](std::stop_token reporterStop) {
                auto lastGrowthTime = Clock::now();
                std::int64_t lastBytes = 0;

                std::unique_lock lock(reporterMutex);
                while (!downloadFinished && !reporterStop.stop_requested()) {
                    const bool wokenDone =
                        reporterCv.wait_for(lock, reporterStop, interval, [&] {
                            return downloadFinished;
                        });
                    if (wokenDone || reporterStop.stop_requested()) {
                        break;
                    }
                    lock.unlock();

                    if (services.isCancelled()) {
                        downloadStop.request_stop();
                        return;
                    }

                    const auto currentBytes = session.currentPayloadBytes();
                    const std::int64_t bytesNow = currentBytes.value_or(0);
                    const auto now = Clock::now();
                    if (bytesNow > lastBytes) {
                        lastBytes = bytesNow;
                        lastGrowthTime = now;
                    } else if (stallTimeout.count() > 0 && (now - lastGrowthTime) >= stallTimeout) {
                        stalled.store(true);
                        downloadStop.request_stop();
                        return;
                    }

                    if (services.supportsKeepAlive()) {
                        std::optional<int> percent = std::nullopt;
                        if (totalBytes.has_value() && *totalBytes > 0) {
                            const auto rawPct = (bytesNow * 100) / *totalBytes;
                            percent = static_cast<int>(std::clamp<std::int64_t>(rawPct, 0, 100));
                        }
                        const tc4::pluginsdk::Progress progress{
                            .source = path,
                            .destination = std::nullopt,
                            .bytesTransferred = currentBytes,
                            .totalBytes = totalBytes,
                            .percent = percent,
                        };
                        if (!services.report(progress)) {
                            cancelledByReport.store(true);
                            downloadStop.request_stop();
                            return;
                        }
                    }

                    lock.lock();
                }
            });

            struct ReporterStopGuard {
                std::mutex &mutex;
                std::condition_variable_any &cv;
                bool &done;
                std::jthread &thread;
                ~ReporterStopGuard() {
                    {
                        const std::scoped_lock lock(mutex);
                        done = true;
                    }
                    cv.notify_all();
                    thread.request_stop();
                }
            } stopGuard{reporterMutex, reporterCv, downloadFinished, reporter};

            try {
                source_->download(parsed->deviceName,
                                  parsed->innerPath,
                                  session.payloadPath(),
                                  downloadStop.get_token());
            } catch (...) {
                // Reporter joins cleanly as stopGuard exits before rethrowing.
                if (cancelledByReport.load() || services.isCancelled()) {
                    throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Cancelled, {});
                }
                if (stalled.load()) {
                    throw tc4::pluginsdk::PluginError(
                        tc4::pluginsdk::ErrorKind::Failed,
                        "Download from iPhone stalled with no progress.");
                }
                throw;
            }
        }

        if (cancelledByReport.load() || services.isCancelled()) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Cancelled, {});
        }
        if (stalled.load()) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Failed,
                                              "Download from iPhone stalled with no progress.");
        }

        const int readFd = session.finalizeAndOpenReadOnly(expectedSize);
        return std::make_unique<LocalFileReadStream>(readFd, offset);
    } catch (const std::exception &ex) {
        rethrowAsPluginError(ex);
    }
}

tc4::pluginsdk::PluginServer
makeIPhonePluginServer(std::shared_ptr<AFCSource> source,
                       IPhoneFileSystemOptions fsOptions,
                       tc4::pluginsdk::PluginServerOptions serverOptions) {
    return tc4::pluginsdk::PluginServer(
        tc4::pluginsdk::PluginServerConfig{
            .id = kPluginId,
            .displayName = kPluginDisplayName,
            .fileSystem =
                std::make_shared<IPhoneFileSystem>(std::move(source), std::move(fsOptions)),
        },
        serverOptions);
}

} // namespace tc4::sample::iphone
