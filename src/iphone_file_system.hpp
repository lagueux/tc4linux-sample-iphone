#pragma once

#include "afc_source.hpp"
#include "staging.hpp"

#include <tc4/pluginsdk/file_system_plugin.hpp>
#include <tc4/pluginsdk/plugin_server.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace tc4::sample::iphone {

inline constexpr const char *kPluginId = "com.tc4linux.sample.iphone";
inline constexpr const char *kPluginDisplayName = "iPhone";

struct IPhoneFileSystemOptions {
    std::chrono::milliseconds progressInterval{std::chrono::seconds{1}};
    std::chrono::milliseconds downloadStallTimeout{std::chrono::seconds{90}};
    std::filesystem::path stagingRoot{}; // Empty => resolveStagingRoot()
    std::uint64_t stagingSafetyMarginBytes = kStagingSafetyMarginBytes;
    std::shared_ptr<DiskSpaceChecker> diskSpaceChecker = std::make_shared<PosixDiskSpaceChecker>();
};

// Pull-based stream over an already-unlinked read-only file descriptor.
// Even SIGKILL leaves zero bytes on disk once constructed.
class LocalFileReadStream final : public tc4::pluginsdk::PluginReadStream {
  public:
    LocalFileReadStream(int ownedFd, std::uint64_t offset);
    ~LocalFileReadStream() override;

    QByteArray read(int maxBytes, tc4::pluginsdk::HostServices &services) override;
    void close() override;

  private:
    int fd_ = -1;
};

// Read-only iPhone AFC FileSystemPlugin.
// Deliberately adopts ZERO mutation traits (Writable/Deletable/DirectoryCreating/Renamable/
// Resumable), so tc4::pluginsdk::fileSystemCapabilitiesOf(*this) == 0.
class IPhoneFileSystem final : public tc4::pluginsdk::FileSystemPlugin {
  public:
    explicit IPhoneFileSystem(std::shared_ptr<AFCSource> source = std::make_shared<CliAFCSource>(),
                              IPhoneFileSystemOptions options = {});

    void connect(tc4::pluginsdk::HostServices &services) override;

    void list(const std::string &path,
              const tc4::pluginsdk::EntryBatchSink &sink,
              tc4::pluginsdk::HostServices &services) override;

    tc4::pluginsdk::Entry stat(const std::string &path,
                               tc4::pluginsdk::HostServices &services) override;

    std::unique_ptr<tc4::pluginsdk::PluginReadStream>
    openRead(const std::string &path,
             std::uint64_t offset,
             tc4::pluginsdk::HostServices &services) override;

  private:
    std::shared_ptr<AFCSource> source_;
    IPhoneFileSystemOptions options_;
    std::filesystem::path stagingRoot_;
};

// Builds a configured PluginServer for both production main() and wire integration tests.
[[nodiscard]] tc4::pluginsdk::PluginServer
makeIPhonePluginServer(std::shared_ptr<AFCSource> source = std::make_shared<CliAFCSource>(),
                       IPhoneFileSystemOptions fsOptions = {},
                       tc4::pluginsdk::PluginServerOptions serverOptions = {});

} // namespace tc4::sample::iphone
