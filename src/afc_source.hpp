#pragma once

#include "afc_listing.hpp"
#include "device_tree.hpp"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace tc4::sample::iphone {

struct ProcessOptions {
    // <= 0 ms disables the hard total cap (lifetime governed by inactivityTimeout and stop_token).
    std::chrono::milliseconds totalTimeout{std::chrono::seconds{60}};
    std::optional<std::chrono::milliseconds> inactivityTimeout = std::nullopt;
    std::size_t maxOutputBytes = std::size_t{16} << 20U;
};

// Mockable subprocess execution seam (no shell, direct argv execution).
class ProcessRunner {
  public:
    virtual ~ProcessRunner() = default;
    [[nodiscard]] virtual ProcessResult run(const std::string &executableName,
                                            const std::vector<std::string> &args,
                                            const ProcessOptions &options,
                                            std::stop_token stopToken) = 0;
};

// Production POSIX runner using posix_spawn + process group + poll + eventfd + addclosefrom_np.
class PosixProcessRunner final : public ProcessRunner {
  public:
    [[nodiscard]] ProcessResult run(const std::string &executableName,
                                    const std::vector<std::string> &args,
                                    const ProcessOptions &options,
                                    std::stop_token stopToken) override;
};

// Abstract device/AFC transport seam for hardware-free testing of IPhoneFileSystem.
class AFCSource {
  public:
    virtual ~AFCSource() = default;

    [[nodiscard]] virtual std::vector<ResolvedDevice> devices(std::stop_token stopToken) = 0;

    [[nodiscard]] virtual std::vector<DeviceItem> items(const std::string &deviceName,
                                                        const std::string &innerPath,
                                                        std::stop_token stopToken) = 0;

    // Default implementation scans parent `items()` so simple mocks stay concise;
    // CliAFCSource overrides with O(1) `afcclient info`.
    [[nodiscard]] virtual std::optional<DeviceItem> statItem(const std::string &deviceName,
                                                             const std::string &innerPath,
                                                             std::stop_token stopToken);

    virtual void download(const std::string &deviceName,
                          const std::string &innerPath,
                          const std::filesystem::path &localDestination,
                          std::stop_token stopToken) = 0;
};

// Per-operation timeout budgets respecting host SDK 2 deadlines (fs.stat < 30s, fs.list < 180s).
struct CliAfcTimeouts {
    std::chrono::milliseconds ideviceId{std::chrono::seconds{5}};
    std::chrono::milliseconds ideviceInfo{std::chrono::seconds{5}};
    std::chrono::milliseconds deviceListInfoCap{std::chrono::seconds{20}};
    std::chrono::milliseconds statTotalBudget{std::chrono::seconds{20}};
    std::chrono::milliseconds afcInfo{std::chrono::seconds{10}};
    std::chrono::milliseconds listInactivity{std::chrono::seconds{15}};
    std::chrono::milliseconds listTotal{std::chrono::seconds{150}};
    // 0 ms = no hard total cap; IPhoneFileSystem's no-growth stall watchdog + stop_token govern downloads.
    std::chrono::milliseconds downloadTotal{std::chrono::milliseconds{0}};
};

// Drives system-installed libimobiledevice CLI tools (`idevice_id`, `ideviceinfo`, `afcclient`)
// from PATH without bundling any `.so` binaries.
class CliAFCSource final : public AFCSource {
  public:
    explicit CliAFCSource(std::shared_ptr<ProcessRunner> runner = std::make_shared<PosixProcessRunner>(),
                          CliAfcTimeouts timeouts = {});

    [[nodiscard]] std::vector<ResolvedDevice> devices(std::stop_token stopToken) override;

    [[nodiscard]] std::vector<DeviceItem> items(const std::string &deviceName,
                                                const std::string &innerPath,
                                                std::stop_token stopToken) override;

    [[nodiscard]] std::optional<DeviceItem> statItem(const std::string &deviceName,
                                                     const std::string &innerPath,
                                                     std::stop_token stopToken) override;

    void download(const std::string &deviceName,
                  const std::string &innerPath,
                  const std::filesystem::path &localDestination,
                  std::stop_token stopToken) override;

  private:
    using Clock = std::chrono::steady_clock;

    [[nodiscard]] std::vector<std::string> listConnectedUdids(std::chrono::milliseconds timeout,
                                                              std::stop_token stopToken);

    [[nodiscard]] std::vector<ResolvedDevice>
    resolveConnectedDevices(const std::vector<std::string> &udids,
                            Clock::time_point infoDeadline,
                            std::stop_token stopToken);

    [[nodiscard]] std::string ensureDevicePresent(const std::string &deviceName,
                                                  Clock::time_point deadline,
                                                  std::chrono::milliseconds reserveForFollowUp,
                                                  std::stop_token stopToken);

    [[nodiscard]] std::optional<std::string> cachedUdid(const std::string &deviceName) const;
    void updateCache(const std::vector<ResolvedDevice> &resolved);

    std::shared_ptr<ProcessRunner> runner_;
    CliAfcTimeouts timeouts_;
    mutable std::mutex cacheMutex_;
    std::map<std::string, std::string> nameToUdid_;
};

} // namespace tc4::sample::iphone
