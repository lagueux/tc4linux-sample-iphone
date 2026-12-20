#pragma once

#include "afc_source.hpp"
#include "staging.hpp"

#include <tc4/pluginsdk/file_system_plugin.hpp>
#include <tc4/pluginsdk/host_services.hpp>
#include <tc4/pluginsdk/wire.hpp>

#include <QByteArray>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace tc4::sample::iphone::testutil {

struct ProcessInvocation {
    std::string executable;
    std::vector<std::string> args;
    ProcessOptions options;
};

class FakeProcessRunner final : public ProcessRunner {
  public:
    using Handler = std::function<ProcessResult(
        const std::string &, const std::vector<std::string> &, const ProcessOptions &, std::stop_token)>;

    explicit FakeProcessRunner(Handler handler) : handler_(std::move(handler)) {}

    ProcessResult run(const std::string &executableName,
                      const std::vector<std::string> &args,
                      const ProcessOptions &options,
                      std::stop_token stopToken) override {
        {
            const std::scoped_lock lock(mutex_);
            invocations_.push_back(
                ProcessInvocation{.executable = executableName, .args = args, .options = options});
        }
        return handler_(executableName, args, options, stopToken);
    }

    [[nodiscard]] std::vector<ProcessInvocation> invocations() const {
        const std::scoped_lock lock(mutex_);
        return invocations_;
    }

  private:
    Handler handler_;
    mutable std::mutex mutex_;
    std::vector<ProcessInvocation> invocations_;
};

class FakeDiskSpaceChecker final : public DiskSpaceChecker {
  public:
    explicit FakeDiskSpaceChecker(std::optional<std::uint64_t> available) : available_(available) {}

    std::optional<std::uint64_t> availableBytes(const std::filesystem::path &) const override {
        return available_;
    }

  private:
    std::optional<std::uint64_t> available_;
};

class RecordingHostServices final : public tc4::pluginsdk::HostServices {
  public:
    RecordingHostServices(int granted, bool reportAnswer = true)
        : granted_(granted), reportAnswer_(reportAnswer) {}

    bool report(const tc4::pluginsdk::Progress &progress) override {
        {
            const std::scoped_lock lock(mutex_);
            reports_.push_back(progress);
        }
        return reportAnswer_;
    }

    int grantedServices() const noexcept override { return granted_; }
    std::stop_token stopToken() const noexcept override { return stopSource_.get_token(); }
    void requestStop() { stopSource_.request_stop(); }

    void log(const tc4::pluginsdk::LogEvent &event) override {
        const std::scoped_lock lock(mutex_);
        logs_.push_back(event);
    }

    std::optional<std::string> request(const tc4::pluginsdk::Prompt &) override {
        return std::nullopt;
    }

    std::optional<std::string> secret(const tc4::pluginsdk::SecretOperation &) override {
        return std::nullopt;
    }

    [[nodiscard]] std::vector<tc4::pluginsdk::Progress> reports() const {
        const std::scoped_lock lock(mutex_);
        return reports_;
    }

  private:
    int granted_ = 0;
    bool reportAnswer_ = true;
    std::stop_source stopSource_;
    mutable std::mutex mutex_;
    std::vector<tc4::pluginsdk::Progress> reports_;
    std::vector<tc4::pluginsdk::LogEvent> logs_;
};

class FakeAFCSource final : public AFCSource {
  public:
    std::vector<ResolvedDevice> deviceList = {
        ResolvedDevice{.displayName = "iPhone", .udid = "00008110-001A2B3C4D5E6F78"}};
    std::map<std::string, std::vector<DeviceItem>> folders;
    std::map<std::string, std::string> files;
    std::optional<std::string> downloadedContentOverride = std::nullopt;
    int slowSteps = 0;
    std::chrono::milliseconds slowStepDelay{std::chrono::milliseconds{15}};
    bool stallWithoutWriting = false;
    std::optional<tc4::pluginsdk::PluginError> failure = std::nullopt;

    [[nodiscard]] int downloads() const noexcept { return downloads_.load(); }
    [[nodiscard]] bool wasCancelled() const noexcept { return cancelled_.load(); }

    std::vector<ResolvedDevice> devices(std::stop_token stopToken) override {
        if (stopToken.stop_requested()) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Cancelled, {});
        }
        if (failure) {
            throw *failure;
        }
        return deviceList;
    }

    std::vector<DeviceItem> items(const std::string &deviceName,
                                  const std::string &innerPath,
                                  std::stop_token stopToken) override {
        if (stopToken.stop_requested()) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Cancelled, {});
        }
        if (failure) {
            throw *failure;
        }
        const std::string key = deviceName + "/" + innerPath;
        const auto found = folders.find(key);
        if (found == folders.end()) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound, innerPath);
        }
        return found->second;
    }

    void download(const std::string &deviceName,
                  const std::string &innerPath,
                  const std::filesystem::path &localDestination,
                  std::stop_token stopToken) override {
        ++downloads_;
        if (failure) {
            throw *failure;
        }
        if (stallWithoutWriting) {
            std::ofstream out(localDestination, std::ios::binary | std::ios::trunc);
            out.flush();
            std::mutex mtx;
            std::condition_variable_any cv;
            std::unique_lock lock(mtx);
            static_cast<void>(cv.wait_for(lock, stopToken, std::chrono::seconds{10}, [&] {
                return stopToken.stop_requested();
            }));
            if (stopToken.stop_requested()) {
                cancelled_.store(true);
                throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Cancelled, {});
            }
            return;
        }

        if (slowSteps > 0) {
            std::ofstream out(localDestination, std::ios::binary | std::ios::trunc);
            std::mutex mtx;
            std::condition_variable_any cv;
            for (int step = 0; step < slowSteps; ++step) {
                std::unique_lock lock(mtx);
                const bool stopped = cv.wait_for(lock, stopToken, slowStepDelay, [&] {
                    return stopToken.stop_requested();
                });
                if (stopped || stopToken.stop_requested()) {
                    cancelled_.store(true);
                    throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::Cancelled, {});
                }
                out.put('*');
                out.flush();
            }
            return;
        }

        const std::string key = deviceName + "/" + innerPath;
        const auto found = files.find(key);
        if (found == files.end()) {
            throw tc4::pluginsdk::PluginError(tc4::pluginsdk::ErrorKind::NotFound, innerPath);
        }
        const std::string &payload =
            downloadedContentOverride ? *downloadedContentOverride : found->second;
        std::ofstream out(localDestination, std::ios::binary | std::ios::trunc);
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        out.flush();
    }

  private:
    std::atomic<int> downloads_{0};
    std::atomic<bool> cancelled_{false};
};

inline QByteArray drainStream(tc4::pluginsdk::PluginReadStream &stream,
                              tc4::pluginsdk::HostServices &services,
                              int chunkBytes = 4) {
    QByteArray all;
    for (;;) {
        const QByteArray next = stream.read(chunkBytes, services);
        if (next.isEmpty()) {
            return all;
        }
        all.append(next);
    }
}

struct ScopedTempDir {
    std::filesystem::path path;

    ScopedTempDir() {
        const std::string tmplStr =
            (std::filesystem::temp_directory_path() / "tc4-iphone-test-XXXXXX").string();
        std::vector<char> tmpl(tmplStr.begin(), tmplStr.end());
        tmpl.push_back('\0');
        if (::mkdtemp(tmpl.data()) == nullptr) {
            throw std::runtime_error("mkdtemp failed");
        }
        path = std::filesystem::path(tmpl.data());
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    ScopedTempDir(const ScopedTempDir &) = delete;
    ScopedTempDir &operator=(const ScopedTempDir &) = delete;
};

} // namespace tc4::sample::iphone::testutil
