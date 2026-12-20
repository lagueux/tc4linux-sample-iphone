#pragma once

// Hardware-free helpers that materialize POSIX `/bin/sh` mock `idevice_id`, `ideviceinfo`, and
// `afcclient` executables in a temporary directory so the real PosixProcessRunner / CliAFCSource /
// iPhone binary can be exercised end-to-end without libimobiledevice-utils or an iPhone.

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace tc4::sample::iphone::testutil {

// Writes `body` to `dir/name` and marks it 0755.
inline std::filesystem::path writeExecutable(const std::filesystem::path &dir,
                                             const std::string &name,
                                             const std::string &body) {
    const auto path = dir / name;
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << body;
        if (!out) {
            throw std::runtime_error("failed to write " + path.string());
        }
    }
    if (::chmod(path.c_str(), 0755) != 0) {
        throw std::runtime_error("chmod failed for " + path.string());
    }
    return path;
}

// RAII environment override (tests run each Catch2 case in its own ctest process).
class ScopedEnv {
  public:
    ScopedEnv(const char *name, const std::optional<std::string> &value) : name_(name) {
        if (const char *prev = std::getenv(name)) {
            previous_ = std::string(prev);
        }
        if (value) {
            ::setenv(name, value->c_str(), 1);
        } else {
            ::unsetenv(name);
        }
    }
    ~ScopedEnv() {
        if (previous_) {
            ::setenv(name_.c_str(), previous_->c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }
    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;

  private:
    std::string name_;
    std::optional<std::string> previous_;
};

// Plain POSIX read loop (avoids GCC 13 -Wnull-dereference false positives in
// std::istreambuf_iterator at -O2). Returns "" when the file cannot be opened.
inline std::string readFileText(const std::filesystem::path &path) {
    std::string out;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return out;
    }
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
        } else if (n == 0 || errno != EINTR) {
            break;
        }
    }
    ::close(fd);
    return out;
}

// Polls until `path` exists and is non-empty, or `timeout` elapses.
inline bool waitForNonEmptyFile(const std::filesystem::path &path,
                                std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        std::error_code ec;
        if (std::filesystem::exists(path, ec) && std::filesystem::file_size(path, ec) > 0 && !ec) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return false;
}

// True once `pid` no longer exists (dead and reaped by its parent / init / subreaper) or
// is a zombie awaiting reaping by an unrelated subreaper.
inline bool processIsGone(pid_t pid) {
    if (::kill(pid, 0) != 0 && errno == ESRCH) {
        return true;
    }
    const std::string text = readFileText("/proc/" + std::to_string(pid) + "/stat");
    const auto close = text.rfind(')');
    return close != std::string::npos && close + 2 < text.size() && text[close + 2] == 'Z';
}

inline bool waitProcessGone(pid_t pid, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (processIsGone(pid)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    return processIsGone(pid);
}

inline constexpr const char *kFakeUdidA = "00008110-AAAA1111";
inline constexpr const char *kFakeUdidB = "00008120-BBBB2222";

// Standard mock toolset. Two devices both named "iPhone" (-> "iPhone (00008110)" and
// "iPhone (00008120)"), and an AFC tree:
//   /Docs/No device found.txt   (25 bytes: "payload: No device found\n")
//   /Docs/[disconnected]        (15 bytes: "[disconnected]\n")
//   /Docs/notes.txt             (6 bytes:  "notes\n")
//   /Docs/escape -> /etc        (symlink; must never be listed / opened)
//   /Crash                      (ls prints one row then SIGKILLs itself mid-listing)
//   /Slow/big.bin               (1000 bytes; get spawns a grandchild `sleep 30` and hangs)
// Environment knobs read by the mocks at spawn time:
//   TC4_FAKE_LOG=<dir>    append argv (0x1f-separated) to <dir>/calls.log; record get details
//   TC4_FAKE_UDIDS="..."  override the UDID list printed by `idevice_id -l`
//   TC4_FAKE_HANG="..."   space-separated tool names that `exec sleep 30` (hang forever)
//   TC4_FAKE_MUXD_DOWN=1  `idevice_id` fails like a stopped usbmuxd
inline void writeStandardFakeTools(const std::filesystem::path &dir) {
    std::filesystem::create_directories(dir);
    const std::string prologue = R"SH(#!/bin/sh
tool=${0##*/}
log=${TC4_FAKE_LOG:-}
if [ -n "$log" ] && [ -d "$log" ]; then
  { printf '%s' "$tool"; for a in "$@"; do printf '\037%s' "$a"; done; printf '\n'; } >> "$log/calls.log"
fi
case " ${TC4_FAKE_HANG:-} " in *" $tool "*) exec /bin/sleep 30 ;; esac
)SH";

    writeExecutable(dir, "idevice_id", prologue + R"SH(
[ "$#" -eq 1 ] && [ "$1" = "-l" ] || { echo "fake idevice_id: bad argv" >&2; exit 99; }
if [ -n "${TC4_FAKE_MUXD_DOWN:-}" ]; then echo "ERROR: Unable to retrieve device list!" >&2; exit 255; fi
if [ "${TC4_FAKE_UDIDS+set}" = set ]; then
  for u in $TC4_FAKE_UDIDS; do printf '%s\n' "$u"; done
else
  printf '00008110-AAAA1111\n00008120-BBBB2222\n'
fi
)SH");

    writeExecutable(dir, "ideviceinfo", prologue + R"SH(
[ "$#" -eq 4 ] && [ "$1" = "-u" ] && [ "$3" = "-k" ] && [ "$4" = "DeviceName" ] || { echo "fake ideviceinfo: bad argv" >&2; exit 99; }
case "$2" in
  00008110-AAAA1111|00008120-BBBB2222) printf 'iPhone\n' ;;
  *) echo "ERROR: Device $2 not found!" >&2; exit 1 ;;
esac
)SH");

    writeExecutable(dir, "afcclient", prologue + R"SH(
[ "$1" = "-u" ] && [ "$3" = "--" ] || { echo "fake afcclient: bad argv" >&2; exit 99; }
case "$2" in
  00008110-AAAA1111|00008120-BBBB2222) ;;
  *) echo "No device found." >&2; exit 1 ;;
esac
shift 3
cmd=$1; shift
info() { printf '{"st_ifmt":"%s","st_size":%s,"st_mtime":1700000000000000000,"st_nlink":1}\n' "$1" "$2"; }
ROW='-rw-r--r--    1 mobile mobile'
case "$cmd" in
  info)
    [ "$#" -eq 1 ] || { echo "fake afcclient: bad info argv" >&2; exit 99; }
    case "$1" in
      /) info S_IFDIR 160 ;;
      /Docs|/Crash|/Slow) info S_IFDIR 128 ;;
      "/Docs/No device found.txt") info S_IFREG 25 ;;
      "/Docs/[disconnected]") info S_IFREG 15 ;;
      /Docs/notes.txt) info S_IFREG 6 ;;
      /Docs/escape) info S_IFLNK 4 ;;
      /Slow/big.bin) info S_IFREG 1000 ;;
      *) printf "Error: Failed to get info for '%s': Object not found (8)\n" "$1" ;;
    esac ;;
  ls)
    [ "$#" -eq 2 ] && [ "$1" = "-l" ] || { echo "fake afcclient: expected ls -l <path>" >&2; exit 99; }
    case "$2" in
      /) printf 'drwxr-xr-x    4 mobile mobile        128 14 Nov 2023 22:13:20 %s\n' Crash Docs Slow ;;
      /Docs)
        printf 'total 3\n'
        printf '%s %10s 14 Nov 2023 22:13:20 %s\n' "$ROW" 25 "No device found.txt" "$ROW" 15 "[disconnected]" "$ROW" 6 notes.txt
        printf 'lrwxr-xr-x    1 mobile mobile          4 14 Nov 2023 22:13:20 escape -> /etc\n' ;;
      /Crash)
        printf '%s %10s 14 Nov 2023 22:13:20 %s\n' "$ROW" 1 partial.txt
        kill -9 $$ ;;
      /Slow) printf '%s %10s 14 Nov 2023 22:13:20 %s\n' "$ROW" 1000 big.bin ;;
      *) printf "Error: Failed to list '%s': Object not found (8)\n" "$2" ;;
    esac ;;
  get)
    [ "$#" -eq 4 ] && [ "$1" = "-f" ] && [ "$2" = "--" ] || { echo "fake afcclient: bad get argv" >&2; exit 99; }
    src=$3; dst=$4
    if [ -n "$log" ] && [ -d "$log" ]; then
      printf '%s\n' "$dst" > "$log/get-dest"
      /bin/readlink /proc/$$/fd/0 > "$log/stdin-target"
      # Inspect this shell's fd table from a nested shell so no redirection is applied in
      # (and no saved-fd copy is added to) the process being inspected.
      /bin/sh -c '/bin/ls -l "/proc/$1/fd" > "$2"' sh "$$" "$log/fds"
    fi
    case "$src" in
      "/Docs/No device found.txt") printf 'payload: No device found\n' > "$dst" ;;
      "/Docs/[disconnected]") printf '[disconnected]\n' > "$dst" ;;
      /Docs/notes.txt) printf 'notes\n' > "$dst" ;;
      /Slow/big.bin)
        printf 'partial' > "$dst"
        /bin/sleep 30 &
        if [ -n "$log" ] && [ -d "$log" ]; then echo $! > "$log/grandchild.pid.tmp"; /bin/mv "$log/grandchild.pid.tmp" "$log/grandchild.pid"; fi
        wait ;;
      *) printf "Error: Failed to open '%s': Object not found (8)\n" "$src" ;;
    esac ;;
  *) echo "fake afcclient: unknown command $cmd" >&2; exit 99 ;;
esac
)SH");
}

} // namespace tc4::sample::iphone::testutil
