// Adversarial PosixProcessRunner + CliAFCSource hardening tests driven by the REAL runner against
// POSIX `/bin/sh` mock tools (zero iPhone hardware, zero libimobiledevice-utils).
#include "afc_source.hpp"
#include "fake_afc_source.hpp"
#include "fake_cli_tools.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <set>
#include <sstream>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using namespace tc4::sample::iphone;
using namespace tc4::sample::iphone::testutil;
using tc4::pluginsdk::ErrorKind;
using tc4::pluginsdk::PluginError;

namespace {

using Clock = std::chrono::steady_clock;

std::vector<std::string> splitLines(const std::string &text) {
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    return lines;
}

// Parses calls.log rows (0x1f-separated argv) for one tool.
std::vector<std::vector<std::string>> callsFor(const std::filesystem::path &logDir,
                                               const std::string &tool) {
    std::vector<std::vector<std::string>> out;
    for (const auto &line : splitLines(readFileText(logDir / "calls.log"))) {
        std::vector<std::string> fields;
        std::string current;
        for (const char ch : line) {
            if (ch == '\x1f') {
                fields.push_back(current);
                current.clear();
            } else {
                current.push_back(ch);
            }
        }
        fields.push_back(current);
        if (!fields.empty() && fields.front() == tool) {
            fields.erase(fields.begin());
            out.push_back(fields);
        }
    }
    return out;
}

ErrorKind kindOf(const std::function<void()> &fn, std::string *detail = nullptr) {
    try {
        fn();
    } catch (const PluginError &err) {
        if (detail != nullptr) {
            *detail = err.detail();
        }
        return err.kind();
    }
    FAIL("expected PluginError");
    return ErrorKind::Failed;
}

// Fixture: mock tools on an isolated PATH plus a call log directory.
struct FakeToolEnv {
    ScopedTempDir tmp;
    std::filesystem::path bin = tmp.path / "fake-bin";
    std::filesystem::path log = tmp.path / "log";
    ScopedEnv path{"PATH", bin.string()};
    ScopedEnv logEnv{"TC4_FAKE_LOG", log.string()};
    ScopedEnv hang{"TC4_FAKE_HANG", std::nullopt};
    ScopedEnv udids{"TC4_FAKE_UDIDS", std::nullopt};
    ScopedEnv muxd{"TC4_FAKE_MUXD_DOWN", std::nullopt};

    FakeToolEnv() {
        writeStandardFakeTools(bin);
        std::filesystem::create_directories(log);
    }
};

} // namespace

TEST_CASE("PosixProcessRunner passes shell metacharacters literally (zero shell interpretation)",
          "[posix_process_runner][adversarial]") {
    ScopedTempDir tmp;
    const auto pwned = tmp.path / "pwned";
    const std::vector<std::string> hostile = {
        "$(touch " + pwned.string() + ")",
        "; touch " + pwned.string(),
        "`touch " + pwned.string() + "`",
        "&& touch " + pwned.string() + " ||",
        "| touch " + pwned.string(),
        "'single' \"double\" \\back",
        "  leading and trailing spaces  ",
        "$HOME ${PATH} * ? [a-z] ~",
        "-n",
        "",
    };
    std::vector<std::string> args = {"%s\\n"};
    args.insert(args.end(), hostile.begin(), hostile.end());

    PosixProcessRunner runner;
    const auto res = runner.run("/usr/bin/printf", args, {}, {});
    REQUIRE(res.exitCode == 0);
    CHECK(splitLines(res.stdoutBytes) == hostile);
    CHECK_FALSE(std::filesystem::exists(pwned));

    // An executable *name* containing metacharacters is never handed to a shell either.
    const auto bad = runner.run("idevice_id; touch " + pwned.string(), {}, {}, {});
    CHECK(bad.toolNotFound);
    const auto bad2 = runner.run("$(touch " + pwned.string() + ")", {}, {}, {});
    CHECK(bad2.toolNotFound);
    CHECK_FALSE(std::filesystem::exists(pwned));
}

TEST_CASE("PosixProcessRunner child sees /dev/null stdin and only fds 0-2 (inheritable fds closed)",
          "[posix_process_runner][adversarial]") {
    PosixProcessRunner runner;

    const auto stdinRes = runner.run("/bin/readlink", {"/proc/self/fd/0"}, {}, {});
    REQUIRE(stdinRes.exitCode == 0);
    CHECK(stdinRes.stdoutBytes == "/dev/null\n");

    // Simulate host wire fds: deliberately inheritable (no O_CLOEXEC) pipe + file descriptors.
    int wire[2]{-1, -1};
    REQUIRE(::pipe(wire) == 0);
    const int devZero = ::open("/dev/zero", O_RDONLY); // inheritable
    REQUIRE(devZero >= 0);

    // `ls` opens exactly one fd of its own (fd 3) to read the directory.
    const auto fdRes = runner.run("/bin/ls", {"-1", "/proc/self/fd"}, {}, {});
    ::close(wire[0]);
    ::close(wire[1]);
    ::close(devZero);
    REQUIRE(fdRes.exitCode == 0);
    const auto lines = splitLines(fdRes.stdoutBytes);
    const std::set<std::string> fds(lines.begin(), lines.end());
    CHECK(fds == std::set<std::string>{"0", "1", "2", "3"});
}

TEST_CASE("PosixProcessRunner child env is deterministic even when parent env is hostile",
          "[posix_process_runner][adversarial]") {
    const ScopedEnv lcAll("LC_ALL", "fr_FR.UTF-8");
    const ScopedEnv tz("TZ", "America/New_York");
    const ScopedEnv noColor("NO_COLOR", std::nullopt);
    const ScopedEnv term("TERM", "xterm-256color");

    PosixProcessRunner runner;
    const auto res = runner.run("/usr/bin/env", {}, {}, {});
    REQUIRE(res.exitCode == 0);
    std::multiset<std::string> relevant;
    for (const auto &line : splitLines(res.stdoutBytes)) {
        for (const char *key : {"LC_ALL=", "TZ=", "NO_COLOR=", "TERM="}) {
            if (line.starts_with(key)) {
                relevant.insert(line);
            }
        }
    }
    CHECK(relevant ==
          std::multiset<std::string>{"LC_ALL=C", "TZ=UTC", "NO_COLOR=1", "TERM=dumb"});
}

TEST_CASE("PosixProcessRunner escalates to SIGKILL for a SIGTERM-ignoring process group",
          "[posix_process_runner][adversarial]") {
    ScopedTempDir tmp;
    const auto pidFile = tmp.path / "grandchild.pid";
    const auto script = writeExecutable(tmp.path,
                                        "stubborn",
                                        "#!/bin/sh\ntrap '' TERM\n/bin/sleep 30 &\necho $! > '" +
                                            pidFile.string() + ".tmp'\n/bin/mv '" +
                                            pidFile.string() + ".tmp' '" + pidFile.string() +
                                            "'\nwhile :; do wait; done\n");

    PosixProcessRunner runner;
    std::stop_source stop;
    std::jthread canceller([&] {
        if (waitForNonEmptyFile(pidFile, std::chrono::seconds{5})) {
            stop.request_stop();
        }
    });
    const auto started = Clock::now();
    const auto res =
        runner.run(script.string(), {}, ProcessOptions{.totalTimeout = std::chrono::seconds{20}},
                   stop.get_token());
    const auto elapsed = Clock::now() - started;
    canceller.join();

    CHECK(res.cancelled);
    CHECK(res.signaled);
    CHECK(res.termSignal == SIGKILL);
    CHECK(elapsed < std::chrono::seconds{3});
    const pid_t grandchild = std::stoi(readFileText(pidFile));
    CHECK(waitProcessGone(grandchild, std::chrono::seconds{2}));
}

TEST_CASE("CliAFCSource end-to-end: duplicate names, tricky filenames, symlinks, clean bytes",
          "[cli_afc_source][adversarial]") {
    FakeToolEnv env;
    CliAFCSource source;

    const auto devs = source.devices({});
    REQUIRE(devs.size() == 2);
    CHECK(devs[0] == ResolvedDevice{.displayName = "iPhone (00008110)", .udid = kFakeUdidA});
    CHECK(devs[1] == ResolvedDevice{.displayName = "iPhone (00008120)", .udid = kFakeUdidB});

    // Folder holding files literally named like error markers lists without false disconnects.
    const auto docs = source.items("iPhone (00008120)", "Docs", {});
    std::vector<std::string> names;
    for (const auto &item : docs) {
        names.push_back(item.name);
        CHECK_FALSE(item.isFolder);
    }
    CHECK(names == std::vector<std::string>{"[disconnected]", "No device found.txt", "notes.txt"});

    // Symlink: stat refuses, list refuses.
    CHECK_FALSE(source.statItem("iPhone (00008120)", "Docs/escape", {}).has_value());
    CHECK(kindOf([&] { static_cast<void>(source.items("iPhone (00008120)", "Docs/escape", {})); }) ==
          ErrorKind::NotFound);

    // Regular file cannot be listed.
    std::string detail;
    CHECK(kindOf([&] { static_cast<void>(source.items("iPhone (00008120)", "Docs/notes.txt", {})); },
                 &detail) == ErrorKind::Failed);
    CHECK(detail.find("Not a directory") != std::string::npos);

    // Downloads deliver exact bytes, including payloads that themselves contain marker text.
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"Docs/No device found.txt", "payload: No device found\n"},
        {"Docs/[disconnected]", "[disconnected]\n"},
        {"Docs/notes.txt", "notes\n"},
    };
    for (const auto &[inner, bytes] : expected) {
        INFO(inner);
        const auto st = source.statItem("iPhone (00008120)", inner, {});
        REQUIRE(st.has_value());
        CHECK(st->size == static_cast<std::int64_t>(bytes.size()));
        const auto dest = env.tmp.path / "dl.bin";
        std::filesystem::remove(dest);
        source.download("iPhone (00008120)", inner, dest, {});
        CHECK(readFileText(dest) == bytes);
    }

    // Every afcclient call targeted the right UDID with `--` before the subcommand.
    for (const auto &call : callsFor(env.log, "afcclient")) {
        REQUIRE(call.size() >= 4);
        CHECK(call[0] == "-u");
        CHECK(call[1] == kFakeUdidB);
        CHECK(call[2] == "--");
    }
}

TEST_CASE("CliAFCSource passes hostile inner paths to afcclient as one literal argv element",
          "[cli_afc_source][adversarial]") {
    FakeToolEnv env;
    CliAFCSource source;
    const std::string hostile = "Docs/$(touch pwned); `id` 'q\" sp & | > out";
    // statItem maps afcclient "Object not found" to nullopt (fs.stat NotFound).
    CHECK_FALSE(source.statItem("iPhone (00008110)", hostile, {}).has_value());
    bool sawLiteral = false;
    for (const auto &call : callsFor(env.log, "afcclient")) {
        if (call.size() == 5 && call[3] == "info") {
            CHECK(call[4] == "/" + hostile);
            sawLiteral = true;
        }
    }
    CHECK(sawLiteral);
    CHECK_FALSE(std::filesystem::exists(std::filesystem::current_path() / "pwned"));
    CHECK_FALSE(std::filesystem::exists(std::filesystem::current_path() / "out"));
}

TEST_CASE("CliAFCSource WIFSIGNALED mid-listing yields disconnect error and no partial listing",
          "[cli_afc_source][adversarial]") {
    FakeToolEnv env;
    CliAFCSource source;
    std::string detail;
    std::vector<DeviceItem> leaked;
    CHECK(kindOf([&] { leaked = source.items("iPhone (00008110)", "Crash", {}); }, &detail) ==
          ErrorKind::Failed);
    CHECK(detail.find("disconnected") != std::string::npos);
    CHECK(leaked.empty());
}

TEST_CASE("CliAFCSource pre-flight idevice_id rejects an unplugged UDID before any afcclient call",
          "[cli_afc_source][adversarial]") {
    FakeToolEnv env;
    CliAFCSource source;
    REQUIRE(source.devices({}).size() == 2); // warm cache with both devices

    // Device B is unplugged: only A remains.
    const ScopedEnv onlyA("TC4_FAKE_UDIDS", std::string(kFakeUdidA));
    std::filesystem::remove(env.log / "calls.log");

    CHECK(kindOf([&] { static_cast<void>(source.items("iPhone (00008120)", "Docs", {})); }) ==
          ErrorKind::NotFound);
    CHECK(kindOf([&] {
              static_cast<void>(source.statItem("iPhone (00008120)", "Docs/notes.txt", {}));
          }) == ErrorKind::NotFound);
    CHECK(kindOf([&] {
              source.download("iPhone (00008120)", "Docs/notes.txt", env.tmp.path / "x", {});
          }) == ErrorKind::NotFound);
    CHECK(callsFor(env.log, "afcclient").empty());
    CHECK_FALSE(callsFor(env.log, "idevice_id").empty());

    // No devices at all.
    const ScopedEnv none("TC4_FAKE_UDIDS", std::string());
    CHECK(source.devices({}).empty());
    CHECK(callsFor(env.log, "afcclient").empty());
}

TEST_CASE("CliAFCSource missing tools / usbmuxd produce actionable install guidance",
          "[cli_afc_source][adversarial]") {
    const auto expectGuidance = [](const std::string &detail, const std::string &tool) {
        INFO(detail);
        CHECK(detail.find(tool) != std::string::npos);
        CHECK(detail.find("libimobiledevice-utils") != std::string::npos);
        CHECK(detail.find("usbmuxd") != std::string::npos);
    };

    SECTION("empty PATH") {
        const ScopedEnv path("PATH", std::nullopt);
        CliAFCSource source;
        std::string detail;
        CHECK(kindOf([&] { static_cast<void>(source.devices({})); }, &detail) == ErrorKind::Failed);
        expectGuidance(detail, "idevice_id");
    }

    SECTION("ideviceinfo missing") {
        FakeToolEnv env;
        std::filesystem::remove(env.bin / "ideviceinfo");
        CliAFCSource source;
        std::string detail;
        CHECK(kindOf([&] { static_cast<void>(source.devices({})); }, &detail) == ErrorKind::Failed);
        expectGuidance(detail, "ideviceinfo");
    }

    SECTION("afcclient missing") {
        FakeToolEnv env;
        std::filesystem::remove(env.bin / "afcclient");
        CliAFCSource source;
        REQUIRE(source.devices({}).size() == 2);
        std::string detail;
        CHECK(kindOf([&] { static_cast<void>(source.items("iPhone (00008110)", "", {})); },
                     &detail) == ErrorKind::Failed);
        expectGuidance(detail, "afcclient");
        detail.clear();
        CHECK(kindOf([&] {
                  static_cast<void>(source.statItem("iPhone (00008110)", "Docs/notes.txt", {}));
              },
                     &detail) == ErrorKind::Failed);
        expectGuidance(detail, "afcclient");
    }

    SECTION("usbmuxd not running") {
        FakeToolEnv env;
        const ScopedEnv down("TC4_FAKE_MUXD_DOWN", std::string("1"));
        CliAFCSource source;
        std::string detail;
        CHECK(kindOf([&] { static_cast<void>(source.devices({})); }, &detail) == ErrorKind::Failed);
        CHECK(detail.find("usbmuxd") != std::string::npos);
        CHECK(detail.find("libimobiledevice-utils") != std::string::npos);
    }
}

TEST_CASE("CliAFCSource fs.stat stays inside its total budget even when every tool hangs",
          "[cli_afc_source][adversarial]") {
    // Production default must leave headroom under the host's 30 s fs.stat bound (< 25 s).
    CHECK(CliAfcTimeouts{}.statTotalBudget < std::chrono::seconds{25});
    CHECK(CliAfcTimeouts{}.ideviceId + CliAfcTimeouts{}.afcInfo <= CliAfcTimeouts{}.statTotalBudget);

    FakeToolEnv env;
    CliAfcTimeouts scaled;
    scaled.ideviceId = std::chrono::milliseconds{200};
    scaled.ideviceInfo = std::chrono::milliseconds{200};
    scaled.deviceListInfoCap = std::chrono::milliseconds{400};
    scaled.statTotalBudget = std::chrono::milliseconds{800};
    scaled.afcInfo = std::chrono::milliseconds{300};

    SECTION("ideviceinfo + afcclient hang (cache miss path)") {
        const ScopedEnv hang("TC4_FAKE_HANG", std::string("ideviceinfo afcclient"));
        CliAFCSource source(std::make_shared<PosixProcessRunner>(), scaled);
        const auto started = Clock::now();
        // ideviceinfo hangs -> name falls back to UDID; stat via that UDID name then hangs in afcclient.
        CHECK(kindOf([&] { static_cast<void>(source.statItem(kFakeUdidA, "Docs/notes.txt", {})); }) ==
              ErrorKind::Failed);
        const auto elapsed = Clock::now() - started;
        CHECK(elapsed < scaled.statTotalBudget + std::chrono::milliseconds{600});
    }

    SECTION("idevice_id hangs") {
        const ScopedEnv hang("TC4_FAKE_HANG", std::string("idevice_id"));
        CliAFCSource source(std::make_shared<PosixProcessRunner>(), scaled);
        const auto started = Clock::now();
        std::string detail;
        CHECK(kindOf([&] { static_cast<void>(source.statItem("iPhone (00008110)", "Docs", {})); },
                     &detail) == ErrorKind::Failed);
        CHECK(detail.find("timed out") != std::string::npos);
        CHECK(Clock::now() - started < scaled.statTotalBudget + std::chrono::milliseconds{600});
    }
}

TEST_CASE("CliAFCSource cancellation kills the whole afcclient process group promptly",
          "[cli_afc_source][adversarial]") {
    FakeToolEnv env;
    CliAFCSource source;
    std::stop_source stop;
    const auto pidFile = env.log / "grandchild.pid";
    std::jthread canceller([&] {
        if (waitForNonEmptyFile(pidFile, std::chrono::seconds{5})) {
            stop.request_stop();
        }
    });
    const auto started = Clock::now();
    CHECK(kindOf([&] {
              source.download("iPhone (00008110)", "Slow/big.bin", env.tmp.path / "big.bin",
                              stop.get_token());
          }) == ErrorKind::Cancelled);
    const auto elapsed = Clock::now() - started;
    canceller.join();
    CHECK(elapsed < std::chrono::seconds{3});
    REQUIRE(std::filesystem::exists(pidFile));
    const pid_t grandchild = std::stoi(readFileText(pidFile));
    CHECK(waitProcessGone(grandchild, std::chrono::seconds{2}));
}
