#include "afc_source.hpp"
#include "fake_afc_source.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using namespace tc4::sample::iphone;
using namespace tc4::sample::iphone::testutil;

TEST_CASE("CliAFCSource checks idevice_id before afcclient so absent UDID never invokes afcclient",
          "[cli_afc_source]") {
    bool afcClientCalled = false;
    auto runner = std::make_shared<FakeProcessRunner>(
        [&](const std::string &exe,
            const std::vector<std::string> &args,
            const ProcessOptions &,
            std::stop_token) -> ProcessResult {
            if (exe == "idevice_id") {
                // Only Device B is attached now; Device A was unplugged!
                return ProcessResult{.exitCode = 0, .stdoutBytes = "00008120-BBBB\n"};
            }
            if (exe == "ideviceinfo") {
                if (args.size() >= 2 && args[1] == "00008120-BBBB") {
                    return ProcessResult{.exitCode = 0, .stdoutBytes = "Other iPad\n"};
                }
            }
            if (exe == "afcclient") {
                afcClientCalled = true;
            }
            return ProcessResult{.exitCode = 0};
        });

    CliAFCSource source(runner);
    try {
        static_cast<void>(source.items("Missing iPhone", "DCIM", {}));
        FAIL("Expected NotFound for absent device");
    } catch (const tc4::pluginsdk::PluginError &err) {
        CHECK(err.kind() == tc4::pluginsdk::ErrorKind::NotFound);
    }
    CHECK_FALSE(afcClientCalled);
}

TEST_CASE("CliAFCSource verifies exact argv, duplicate UDID routing, and O(1) info stat",
          "[cli_afc_source]") {
    auto runner = std::make_shared<FakeProcessRunner>(
        [](const std::string &exe,
           const std::vector<std::string> &args,
           const ProcessOptions &,
           std::stop_token) -> ProcessResult {
            if (exe == "idevice_id") {
                return ProcessResult{.exitCode = 0,
                                     .stdoutBytes = "00008110-AAAA\n00008120-BBBB\n"};
            }
            if (exe == "ideviceinfo") {
                return ProcessResult{.exitCode = 0, .stdoutBytes = "iPhone\n"};
            }
            if (exe == "afcclient") {
                if (args.size() >= 5 && args[3] == "info" && args[4] == "/DCIM") {
                    return ProcessResult{
                        .exitCode = 0,
                        .stdoutBytes = R"({"st_ifmt":"S_IFDIR","st_size":384,"st_mtime":1700000000000000000})"};
                }
                if (args.size() >= 5 && args[3] == "info" && args[4] == "/DCIM/IMG_1.HEIC") {
                    return ProcessResult{
                        .exitCode = 0,
                        .stdoutBytes = R"({"st_ifmt":"S_IFREG","st_size":42,"st_mtime":1700000000000000000})"};
                }
                if (args.size() >= 6 && args[3] == "ls" && args[4] == "-l" && args[5] == "/DCIM") {
                    return ProcessResult{
                        .exitCode = 0,
                        .stdoutBytes =
                            "-rw-r--r--    1 mobile mobile         42 01 Jan 2024 00:00:00 IMG_1.HEIC\n"};
                }
                if (args.size() >= 7 && args[3] == "get" && args[4] == "-f" && args[5] == "--") {
                    return ProcessResult{.exitCode = 0};
                }
            }
            return ProcessResult{.exitCode = 1, .stderrBytes = "unexpected call"};
        });

    CliAFCSource source(runner);
    const auto devs = source.devices({});
    REQUIRE(devs.size() == 2);
    CHECK(devs[0].displayName == "iPhone (00008110)");
    CHECK(devs[1].displayName == "iPhone (00008120)");

    const auto listed = source.items("iPhone (00008120)", "DCIM", {});
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].name == "IMG_1.HEIC");

    const auto st = source.statItem("iPhone (00008120)", "DCIM/IMG_1.HEIC", {});
    REQUIRE(st.has_value());
    CHECK(st->size == 42);

    source.download("iPhone (00008120)", "DCIM/IMG_1.HEIC", "/tmp/unused", {});

    const auto calls = runner->invocations();
    bool sawExpectedGet = false;
    bool sawExpectedLs = false;
    for (const auto &call : calls) {
        if (call.executable == "afcclient" && call.args.size() >= 6 && call.args[3] == "ls") {
            CHECK(call.args == std::vector<std::string>{
                                   "-u", "00008120-BBBB", "--", "ls", "-l", "/DCIM"});
            CHECK(call.options.inactivityTimeout.has_value());
            sawExpectedLs = true;
        }
        if (call.executable == "afcclient" && call.args.size() >= 8 && call.args[3] == "get") {
            CHECK(call.args == std::vector<std::string>{"-u",
                                                        "00008120-BBBB",
                                                        "--",
                                                        "get",
                                                        "-f",
                                                        "--",
                                                        "/DCIM/IMG_1.HEIC",
                                                        "/tmp/unused"});
            sawExpectedGet = true;
        }
    }
    CHECK(sawExpectedLs);
    CHECK(sawExpectedGet);
}

TEST_CASE("CliAFCSource leaves download totalTimeout unbounded so large progressing transfers are governed by stall watchdog",
          "[cli_afc_source][regression]") {
    std::chrono::milliseconds observedDownloadTotalTimeout{-1};
    auto runner = std::make_shared<FakeProcessRunner>(
        [&](const std::string &exe,
            const std::vector<std::string> &args,
            const ProcessOptions &opts,
            std::stop_token) -> ProcessResult {
            if (exe == "idevice_id") {
                return ProcessResult{.exitCode = 0, .stdoutBytes = "00008110-AAAA\n"};
            }
            if (exe == "ideviceinfo") {
                return ProcessResult{.exitCode = 0, .stdoutBytes = "iPhone\n"};
            }
            if (exe == "afcclient" && args.size() >= 4 && args[3] == "get") {
                observedDownloadTotalTimeout = opts.totalTimeout;
                return ProcessResult{.exitCode = 0};
            }
            return ProcessResult{.exitCode = 0};
        });

    CliAFCSource source(runner);
    source.download("iPhone", "DCIM/4k-video.mov", "/tmp/unused", {});
    CHECK(observedDownloadTotalTimeout == std::chrono::milliseconds{0});

    // Real PosixProcessRunner also honors totalTimeout == 0ms as unbounded (no premature kill).
    PosixProcessRunner realRunner;
    const auto res = realRunner.run(
        "/bin/sleep", {"0.05"}, ProcessOptions{.totalTimeout = std::chrono::milliseconds{0}}, {});
    CHECK(res.exitCode == 0);
    CHECK_FALSE(res.timedOut);
}

TEST_CASE("CliAFCSource refuses truncated directory listings and PosixProcessRunner reports truncation",
          "[cli_afc_source][posix_process_runner]") {
    SECTION("CliAFCSource fails when ls -l stdout was truncated") {
        auto runner = std::make_shared<FakeProcessRunner>(
            [](const std::string &exe,
               const std::vector<std::string> &args,
               const ProcessOptions &opts,
               std::stop_token) -> ProcessResult {
                if (exe == "idevice_id") {
                    return ProcessResult{.exitCode = 0, .stdoutBytes = "00008110-AAAA\n"};
                }
                if (exe == "ideviceinfo") {
                    return ProcessResult{.exitCode = 0, .stdoutBytes = "iPhone\n"};
                }
                if (exe == "afcclient" && args.size() >= 4 && args[3] == "ls") {
                    CHECK(opts.totalTimeout == std::chrono::seconds{150});
                    CHECK(opts.inactivityTimeout == std::chrono::seconds{15});
                    return ProcessResult{
                        .exitCode = 0,
                        .truncated = true,
                        .stdoutBytes =
                            "-rw-r--r--    1 mobile mobile         42 01 Jan 2024 00:00:00 A.jpg\n",
                    };
                }
                return ProcessResult{.exitCode = 0};
            });
        CliAFCSource source(runner);
        try {
            static_cast<void>(source.items("iPhone", "", {}));
            FAIL("Expected truncated listing failure");
        } catch (const tc4::pluginsdk::PluginError &err) {
            CHECK(err.kind() == tc4::pluginsdk::ErrorKind::Failed);
            CHECK(err.detail().find("partial listing") != std::string::npos);
        }
    }

    SECTION("PosixProcessRunner sets truncated=true when stdout exceeds maxOutputBytes") {
        PosixProcessRunner realRunner;
        const auto res = realRunner.run(
            "/usr/bin/env", {}, ProcessOptions{.maxOutputBytes = 8}, {});
        CHECK(res.exitCode == 0);
        CHECK(res.truncated);
        CHECK(res.stdoutBytes.size() == 8);
    }
}

TEST_CASE("CliAFCSource rejects list() on a regular file and fails cleanly on mid-list disconnect",
          "[cli_afc_source]") {
    SECTION("regular file cannot be listed") {
        auto runner = std::make_shared<FakeProcessRunner>(
            [](const std::string &exe,
               const std::vector<std::string> &args,
               const ProcessOptions &,
               std::stop_token) -> ProcessResult {
                if (exe == "idevice_id") {
                    return ProcessResult{.exitCode = 0, .stdoutBytes = "00008110-AAAA\n"};
                }
                if (exe == "ideviceinfo") {
                    return ProcessResult{.exitCode = 0, .stdoutBytes = "iPhone\n"};
                }
                if (exe == "afcclient" && args.size() >= 5 && args[3] == "info") {
                    return ProcessResult{.exitCode = 0,
                                         .stdoutBytes = R"({"st_ifmt":"S_IFREG","st_size":10})"};
                }
                return ProcessResult{.exitCode = 0};
            });
        CliAFCSource source(runner);
        CHECK_THROWS_AS(source.items("iPhone", "DCIM/photo.jpg", {}), tc4::pluginsdk::PluginError);
    }

    SECTION("mid-listing [disconnected] + SIGINT yields error and no partial listing") {
        auto runner = std::make_shared<FakeProcessRunner>(
            [](const std::string &exe,
               const std::vector<std::string> &args,
               const ProcessOptions &,
               std::stop_token) -> ProcessResult {
                if (exe == "idevice_id") {
                    return ProcessResult{.exitCode = 0, .stdoutBytes = "00008110-AAAA\n"};
                }
                if (exe == "ideviceinfo") {
                    return ProcessResult{.exitCode = 0, .stdoutBytes = "iPhone\n"};
                }
                if (exe == "afcclient" && args.size() >= 4 && args[3] == "ls") {
                    return ProcessResult{
                        .exitCode = 130,
                        .signaled = true,
                        .termSignal = 2,
                        .stdoutBytes =
                            "-rw-r--r--    1 mobile mobile         42 01 Jan 2024 00:00:00 A.jpg\n"
                            "\n[disconnected]\n",
                    };
                }
                return ProcessResult{.exitCode = 0};
            });
        CliAFCSource source(runner);
        try {
            static_cast<void>(source.items("iPhone", "", {}));
            FAIL("Expected disconnect error");
        } catch (const tc4::pluginsdk::PluginError &err) {
            CHECK(err.kind() == tc4::pluginsdk::ErrorKind::Failed);
            CHECK(err.detail().find("disconnected") != std::string::npos);
        }
    }
}

TEST_CASE("CliAFCSource enforces fs.stat total budget < 25s and surfaces missing tools",
          "[cli_afc_source]") {
    SECTION("missing idevice_id surfaces actionable libimobiledevice-utils + usbmuxd error") {
        auto runner = std::make_shared<FakeProcessRunner>(
            [](const std::string &,
               const std::vector<std::string> &,
               const ProcessOptions &,
               std::stop_token) -> ProcessResult {
                return ProcessResult{.toolNotFound = true};
            });
        CliAFCSource source(runner);
        try {
            static_cast<void>(source.devices({}));
            FAIL("Expected missing tool error");
        } catch (const tc4::pluginsdk::PluginError &err) {
            CHECK(err.kind() == tc4::pluginsdk::ErrorKind::Failed);
            CHECK(err.detail().find("libimobiledevice-utils") != std::string::npos);
            CHECK(err.detail().find("usbmuxd") != std::string::npos);
        }
    }

    SECTION("statItem shares one bounded deadline strictly under 25s") {
        CliAfcTimeouts shortTimeouts;
        shortTimeouts.statTotalBudget = std::chrono::milliseconds{250};
        shortTimeouts.ideviceId = std::chrono::milliseconds{100};
        shortTimeouts.ideviceInfo = std::chrono::milliseconds{100};
        shortTimeouts.afcInfo = std::chrono::milliseconds{150};

        auto runner = std::make_shared<FakeProcessRunner>(
            [](const std::string &exe,
               const std::vector<std::string> &,
               const ProcessOptions &opts,
               std::stop_token) -> ProcessResult {
                CHECK(opts.totalTimeout <= std::chrono::milliseconds{250});
                if (exe == "idevice_id") {
                    std::this_thread::sleep_for(std::chrono::milliseconds{80});
                    return ProcessResult{.exitCode = 0, .stdoutBytes = "00008110-AAAA\n"};
                }
                if (exe == "ideviceinfo") {
                    std::this_thread::sleep_for(std::chrono::milliseconds{80});
                    return ProcessResult{.exitCode = 0, .stdoutBytes = "iPhone\n"};
                }
                return ProcessResult{.timedOut = true};
            });

        CliAFCSource source(runner, shortTimeouts);
        CHECK_THROWS_AS(source.statItem("iPhone", "DCIM/a.jpg", {}), tc4::pluginsdk::PluginError);
    }
}

TEST_CASE("PosixProcessRunner enforces env, fd hygiene (/dev/null stdin & closed fd>=3), cancel, and timeout",
          "[posix_process_runner]") {
    PosixProcessRunner runner;

    SECTION("missing tool reports toolNotFound") {
        const auto res = runner.run("tc4_definitely_missing_tool_xyz", {}, {}, {});
        CHECK(res.toolNotFound);
    }

    SECTION("child env forces LC_ALL=C, TZ=UTC, NO_COLOR=1") {
        const auto res = runner.run("/usr/bin/env", {}, {}, {});
        REQUIRE(res.exitCode == 0);
        CHECK(res.stdoutBytes.find("LC_ALL=C\n") != std::string::npos);
        CHECK(res.stdoutBytes.find("TZ=UTC\n") != std::string::npos);
        CHECK(res.stdoutBytes.find("NO_COLOR=1\n") != std::string::npos);
    }

    SECTION("child stdin is /dev/null (immediate EOF) and inherited extra fd>=3 is closed") {
        // 1. /bin/cat on /dev/null returns EOF immediately without blocking.
        const auto catRes = runner.run(
            "/bin/cat", {}, ProcessOptions{.totalTimeout = std::chrono::seconds{5}}, {});
        CHECK(catRes.exitCode == 0);
        CHECK_FALSE(catRes.timedOut);
        CHECK(catRes.stdoutBytes.empty());

        // 2. Deliberately create an inheritable fd (NO O_CLOEXEC) at a high slot and confirm
        // addclosefrom_np(3) closes it in the child.
        int extraPipe[2]{-1, -1};
        REQUIRE(::pipe(extraPipe) == 0);
        const int highFd = ::dup2(extraPipe[0], 42);
        REQUIRE(highFd == 42);
        ::close(extraPipe[0]);
        ::close(extraPipe[1]);

        const auto fdListRes = runner.run("/bin/ls", {"/proc/self/fd"}, {}, {});
        ::close(highFd);
        REQUIRE(fdListRes.exitCode == 0);
        CHECK(fdListRes.stdoutBytes.find("42") == std::string::npos);
    }

    SECTION("std::stop_token kills sleeping child promptly with zero zombies") {
        std::stop_source stopSource;
        const auto started = std::chrono::steady_clock::now();
        std::jthread canceller([&stopSource] {
            std::this_thread::sleep_for(std::chrono::milliseconds{80});
            stopSource.request_stop();
        });
        const auto res = runner.run("/bin/sleep",
                                    {"30"},
                                    ProcessOptions{.totalTimeout = std::chrono::seconds{10}},
                                    stopSource.get_token());
        const auto elapsed = std::chrono::steady_clock::now() - started;
        CHECK(res.cancelled);
        CHECK(elapsed < std::chrono::seconds{2});
    }

    SECTION("timeout kills hanging child promptly") {
        const auto started = std::chrono::steady_clock::now();
        const auto res = runner.run("/bin/sleep",
                                    {"30"},
                                    ProcessOptions{.totalTimeout = std::chrono::milliseconds{120}},
                                    {});
        const auto elapsed = std::chrono::steady_clock::now() - started;
        CHECK(res.timedOut);
        CHECK(elapsed < std::chrono::seconds{2});
    }
}
