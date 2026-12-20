#pragma once

#include <tc4/pluginsdk/payloads.hpp>
#include <tc4/pluginsdk/plugin_server.hpp>
#include <tc4/pluginsdk/wire.hpp>

#include <QByteArray>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace tc4::sample::iphone::testutil {

class PipeTestClient {
  public:
    PipeTestClient() {
        static_cast<void>(std::signal(SIGPIPE, SIG_IGN));
        if (::pipe2(toServer_, O_CLOEXEC) != 0 || ::pipe2(fromServer_, O_CLOEXEC) != 0) {
            throw std::runtime_error("pipe2 failed");
        }
    }

    ~PipeTestClient() { stop(); }

    PipeTestClient(const PipeTestClient &) = delete;
    PipeTestClient &operator=(const PipeTestClient &) = delete;

    void startInProcess(tc4::pluginsdk::PluginServer server) {
        server_ = std::make_unique<tc4::pluginsdk::PluginServer>(std::move(server));
        const tc4::pluginsdk::ShellFds fds{.in = toServer_[0], .out = fromServer_[1]};
        serverThread_ = std::thread([this, fds] {
            exitCode_ = server_->run(fds);
            closeFd(fromServer_[1]);
        });
    }

    void launchProcess(const std::string &executablePath,
                       const std::vector<std::string> &extraEnv = {}) {
        posix_spawn_file_actions_t actions{};
        if (::posix_spawn_file_actions_init(&actions) != 0) {
            throw std::runtime_error("posix_spawn_file_actions_init failed");
        }
        ::posix_spawn_file_actions_adddup2(&actions, toServer_[0], STDIN_FILENO);
        ::posix_spawn_file_actions_adddup2(&actions, fromServer_[1], STDOUT_FILENO);
        ::posix_spawn_file_actions_addclosefrom_np(&actions, 3);

        std::string arg0 = executablePath;
        char *argv[] = {arg0.data(), nullptr};

        std::vector<std::string> envStorage;
        if (extraEnv.empty()) {
            const int rc = ::posix_spawn(
                &childPid_, executablePath.c_str(), &actions, nullptr, argv, environ);
            ::posix_spawn_file_actions_destroy(&actions);
            if (rc != 0) {
                throw std::runtime_error("posix_spawn failed for " + executablePath);
            }
        } else {
            envStorage = extraEnv;
            std::vector<char *> envPtrs;
            envPtrs.reserve(envStorage.size() + 1);
            for (auto &item : envStorage) {
                envPtrs.push_back(item.data());
            }
            envPtrs.push_back(nullptr);
            const int rc = ::posix_spawn(
                &childPid_, executablePath.c_str(), &actions, nullptr, argv, envPtrs.data());
            ::posix_spawn_file_actions_destroy(&actions);
            if (rc != 0) {
                throw std::runtime_error("posix_spawn failed for " + executablePath);
            }
        }
        closeFd(toServer_[0]);
        closeFd(fromServer_[1]);
    }

    void sendRaw(const QByteArray &bytes) {
        std::size_t done = 0;
        const auto total = static_cast<std::size_t>(bytes.size());
        while (done < total) {
            const ssize_t n = ::write(
                toServer_[1], std::next(bytes.constData(), static_cast<std::ptrdiff_t>(done)),
                total - done);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                throw std::runtime_error("write to server pipe failed");
            }
            done += static_cast<std::size_t>(n);
        }
    }

    void sendRequest(int id, std::string method, QByteArray payload = {}) {
        sendRaw(tc4::pluginsdk::checkedFrame(tc4::pluginsdk::encode(tc4::pluginsdk::Request{
            .id = id, .method = std::move(method), .payload = std::move(payload)})));
    }

    template <typename T> void sendRequest(int id, std::string method, const T &payload) {
        sendRequest(id, std::move(method), tc4::pluginsdk::encodePayload(payload));
    }

    tc4::pluginsdk::Hello sendHello(
        int services = tc4::pluginsdk::hostsvc::singleReplyKeepAlive |
                       tc4::pluginsdk::hostsvc::requestCancellation,
        int id = 1) {
        sendRequest(id,
                    tc4::pluginsdk::method::hello,
                    tc4::pluginsdk::HostHello{.hostVersion = "1.0.0",
                                              .minimumSDKVersion = tc4::pluginsdk::kMinimumSdkVersion,
                                              .sdkVersion = tc4::pluginsdk::kSdkVersion,
                                              .services = services});
        const auto response = readResponse();
        if (!response || response->error || !response->payload) {
            throw std::runtime_error("hello failed");
        }
        const auto decoded = tc4::pluginsdk::decodePayload<tc4::pluginsdk::Hello>(*response->payload);
        if (!decoded) {
            throw std::runtime_error("invalid hello response");
        }
        return *decoded;
    }

    std::optional<tc4::pluginsdk::Response>
    readResponse(std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
        QByteArray header;
        if (!readExact(header, tc4::pluginsdk::kFrameHeaderBytes, timeout)) {
            return std::nullopt;
        }
        const std::size_t len = tc4::pluginsdk::frameLength(header);
        QByteArray body;
        if (!readExact(body, len, timeout)) {
            return std::nullopt;
        }
        return tc4::pluginsdk::decodeResponse(body);
    }

    std::vector<tc4::pluginsdk::Response>
    readAllFor(int requestId, std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
        std::vector<tc4::pluginsdk::Response> out;
        for (;;) {
            const auto frame = readResponse(timeout);
            if (!frame) {
                break;
            }
            if (frame->id == requestId) {
                out.push_back(*frame);
                if (frame->isFinal || frame->error) {
                    break;
                }
            }
        }
        return out;
    }

    int finish() {
        closeFd(toServer_[1]);
        return waitServer();
    }

    int waitServer() {
        if (serverThread_.joinable()) {
            serverThread_.join();
        }
        if (childPid_ > 0) {
            int status = 0;
            ::waitpid(childPid_, &status, 0);
            childPid_ = -1;
            if (WIFEXITED(status)) {
                exitCode_ = WEXITSTATUS(status);
            } else {
                exitCode_ = 1;
            }
        }
        closeFd(toServer_[0]);
        closeFd(toServer_[1]);
        closeFd(fromServer_[0]);
        closeFd(fromServer_[1]);
        server_.reset();
        return exitCode_;
    }

  private:
    void stop() {
        closeFd(toServer_[1]);
        static_cast<void>(waitServer());
    }

    bool readExact(QByteArray &buf, std::size_t count, std::chrono::milliseconds timeout) {
        buf.resize(static_cast<qsizetype>(count));
        std::size_t got = 0;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (got < count) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0) {
                return false;
            }
            pollfd pfd{.fd = fromServer_[0], .events = POLLIN, .revents = 0};
            const int ready = ::poll(&pfd, 1, static_cast<int>(remaining.count()));
            if (ready < 0 && errno == EINTR) {
                continue;
            }
            if (ready <= 0) {
                return false;
            }
            const ssize_t n = ::read(
                fromServer_[0], std::next(buf.data(), static_cast<std::ptrdiff_t>(got)),
                count - got);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                return false;
            }
            got += static_cast<std::size_t>(n);
        }
        return true;
    }

    static void closeFd(int &fd) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    int toServer_[2]{-1, -1};
    int fromServer_[2]{-1, -1};
    std::unique_ptr<tc4::pluginsdk::PluginServer> server_;
    std::thread serverThread_;
    pid_t childPid_ = -1;
    int exitCode_ = -1;
};

} // namespace tc4::sample::iphone::testutil
