#!/usr/bin/env python3
"""UAT 000071: hardware-free verifier for the read-only iPhone AFC plugin bundle.

Usage:
    ./verify-iphone-bundle.py [path/to/iPhone.tc4lplugin]

Default bundle: $OUT_DIR/iPhone.tc4lplugin, else
$HOME/Developer/tc4/tc4linux-plugins-uat/iPhone.tc4lplugin (make-plugin.sh default).

Checks (stdlib only, no iPhone, no libimobiledevice-utils):
  1. Bundle layout: only Contents/Resources/manifest.json + Contents/Linux/iPhone (mode 0755),
     regular files/dirs only, zero symlinks, zero .so files, zero stale CHECKSUMS* seals.
  2. SDK 2 wire over the plugin's stdin/stdout: hello -> sdkVersion 2, fileSystemCapabilities 0;
     every mutation (openWrite/writeChunk/commitWrite/abortWrite/delete/mkdir/rename/probe)
     -> notSupported.
  3. Empty PATH: fs.list("/") fails with install guidance naming libimobiledevice-utils + usbmuxd.
  4. PATH=./fake-bin: fs.list / fs.stat / fs.openRead / fs.readChunk / fs.closeRead round trip,
     including files literally named "No device found.txt" and "[disconnected]", duplicate device
     names, refused symlink, mid-listing crash, and XDG staging with zero residual files.
Prints "RESULT: PASS" (exit 0) or "RESULT: FAIL" (exit 1).
"""

import base64
import json
import os
import select
import stat
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FAKE_BIN = os.path.join(HERE, "fake-bin")
EXPECTED_ID = "com.tc4linux.sample.iphone"

failures = []
passes = 0


def check(cond, label):
    global passes
    if cond:
        passes += 1
        print("  ok   " + label)
    else:
        failures.append(label)
        print("  FAIL " + label)
    return cond


class Plugin:
    def __init__(self, exe, env):
        self.proc = subprocess.Popen(
            [exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            env=env, close_fds=True)
        self.next_id = 1

    def send(self, method, payload=None):
        rid = self.next_id
        self.next_id += 1
        body = b"" if payload is None else json.dumps(payload).encode()
        env = {"id": rid, "method": method, "payload": base64.b64encode(body).decode()}
        data = json.dumps(env, separators=(",", ":")).encode()
        self.proc.stdin.write(struct.pack(">I", len(data)) + data)
        self.proc.stdin.flush()
        return rid

    def _read_exact(self, n, timeout):
        buf = b""
        fd = self.proc.stdout.fileno()
        while len(buf) < n:
            ready, _, _ = select.select([fd], [], [], timeout)
            if not ready:
                raise TimeoutError("no reply from plugin within %ss" % timeout)
            chunk = os.read(fd, n - len(buf))
            if not chunk:
                raise EOFError("plugin closed stdout")
            buf += chunk
        return buf

    def read_frame(self, timeout=15.0):
        (length,) = struct.unpack(">I", self._read_exact(4, timeout))
        frame = json.loads(self._read_exact(length, timeout))
        if isinstance(frame.get("payload"), str):
            raw = base64.b64decode(frame["payload"])
            frame["payload"] = json.loads(raw) if raw else None
        return frame

    def call(self, method, payload=None):
        """Returns (data_frames, final_frame) for one request, skipping keep-alives."""
        rid = self.send(method, payload)
        frames = []
        while True:
            frame = self.read_frame()
            if frame.get("id") != rid:
                continue
            if frame.get("error") is not None or frame.get("isFinal", True):
                return frames, frame
            frames.append(frame)

    def close(self):
        try:
            self.proc.stdin.close()
        except OSError:
            pass
        try:
            return self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            return -9


def entries_of(frames, final):
    names = []
    for frame in frames + [final]:
        payload = frame.get("payload")
        if isinstance(payload, dict) and "entries" in payload:
            names += [e["name"] for e in payload["entries"]]
    return names


def err_kind(frame):
    err = frame.get("error")
    return err.get("kind") if isinstance(err, dict) else None


def verify_layout(bundle):
    print("[1] bundle layout: " + bundle)
    if not check(os.path.isdir(bundle) and not os.path.islink(bundle), "bundle is a real directory"):
        return None
    found = {}
    for root, dirs, files in os.walk(bundle, followlinks=False):
        for name in dirs + files:
            path = os.path.join(root, name)
            found[os.path.relpath(path, bundle)] = os.lstat(path)
    expected = {"Contents", "Contents/Resources", "Contents/Linux",
                "Contents/Resources/manifest.json", "Contents/Linux/iPhone"}
    check(set(found) == expected, "exactly manifest.json + Linux/iPhone (got %s)" % sorted(found))
    check(all(stat.S_ISDIR(s.st_mode) or stat.S_ISREG(s.st_mode) for s in found.values()),
          "only regular files and directories (zero symlinks/special files)")
    check(not any(".so" in os.path.basename(p) for p in found), "zero bundled .so files")
    check(not any(os.path.basename(p).startswith("CHECKSUMS") for p in found),
          "zero stale CHECKSUMS* seal files")
    exe = os.path.join(bundle, "Contents", "Linux", "iPhone")
    exe_st = found.get("Contents/Linux/iPhone")
    check(exe_st is not None and stat.S_ISREG(exe_st.st_mode)
          and stat.S_IMODE(exe_st.st_mode) == 0o755, "Contents/Linux/iPhone is a 0755 regular file")
    try:
        with open(os.path.join(bundle, "Contents", "Resources", "manifest.json"), "rb") as fh:
            manifest = json.load(fh)
    except (OSError, ValueError) as exc:
        check(False, "manifest.json parses (%s)" % exc)
        return None
    check(manifest.get("id") == EXPECTED_ID and manifest.get("executable") == "iPhone"
          and "filesystem" in manifest.get("types", []), "manifest id/executable/types")
    return exe


def verify_contract(exe, work):
    print("[2] SDK 2 read-only wire contract (empty PATH)")
    env = {"PATH": "", "HOME": os.path.join(work, "home"),
           "XDG_CACHE_HOME": os.path.join(work, "xdg-empty")}
    plugin = Plugin(exe, env)
    _, hello = plugin.call("hello", {"hostVersion": "1.0.0", "minimumSDKVersion": 2,
                                     "sdkVersion": 2, "services": 3})
    payload = hello.get("payload") or {}
    check(payload.get("id") == EXPECTED_ID, "hello id")
    check(payload.get("sdkVersion") == 2, "hello sdkVersion == 2")
    check(payload.get("fileSystemCapabilities") == 0, "hello fileSystemCapabilities == 0")
    mutations = [
        ("fs.openWrite", {"path": "/iPhone/new.txt"}),
        ("fs.writeChunk", {"handle": 1, "data": base64.b64encode(b"x").decode()}),
        ("fs.commitWrite", {"handle": 1}),
        ("fs.abortWrite", {"handle": 1}),
        ("fs.delete", {"path": "/iPhone/a.txt", "isDirectory": False}),
        ("fs.mkdir", {"path": "/iPhone/NewDir"}),
        ("fs.rename", {"path": "/iPhone/a", "newPath": "/iPhone/b", "copy": False}),
        ("fs.probe", {"path": "/iPhone/a"}),
    ]
    for method, args in mutations:
        _, final = plugin.call(method, args)
        check(err_kind(final) == "notSupported", "%s -> notSupported" % method)

    print("[3] missing tools with empty PATH")
    _, final = plugin.call("fs.list", {"path": "/"})
    detail = (final.get("error") or {}).get("detail", "")
    check(err_kind(final) == "failed" and "libimobiledevice-utils" in detail
          and "usbmuxd" in detail, "fs.list / -> install guidance (%s)" % detail[:90])
    check(plugin.close() == 0, "plugin exits 0 on stdin EOF")


def read_file(plugin, path, offset=0):
    _, opened = plugin.call("fs.openRead", {"path": path, "offset": offset})
    if opened.get("error") is not None:
        return None, opened
    handle = opened["payload"]["handle"]
    data = b""
    while True:
        _, chunk = plugin.call("fs.readChunk", {"handle": handle, "maxBytes": 5})
        piece = base64.b64decode(chunk["payload"]["data"]) if chunk.get("payload") else b""
        if not piece:
            break
        data += piece
    _, closed = plugin.call("fs.closeRead", {"handle": handle})
    check(closed.get("error") is None, "fs.closeRead %s" % path)
    return data, opened


def residual_files(root):
    count = 0
    for _, dirs, files in os.walk(root):
        count += len(dirs) + len(files)
    return count


def verify_fake_round_trip(exe, work):
    print("[4] fake-PATH round trip via " + FAKE_BIN)
    for tool in ("idevice_id", "ideviceinfo", "afcclient"):
        path = os.path.join(FAKE_BIN, tool)
        check(os.path.isfile(path) and stat.S_IMODE(os.stat(path).st_mode) == 0o755,
              "fake-bin/%s is 0755" % tool)
    xdg = os.path.join(work, "xdg")
    log = os.path.join(work, "log")
    os.makedirs(log)
    staging = os.path.join(xdg, "tc4linux-sample-iphone")
    env = {"PATH": FAKE_BIN, "HOME": os.path.join(work, "home"), "XDG_CACHE_HOME": xdg,
           "TC4_FAKE_LOG": log}
    plugin = Plugin(exe, env)
    plugin.call("hello", {"hostVersion": "1.0.0", "minimumSDKVersion": 2, "sdkVersion": 2,
                          "services": 3})

    frames, final = plugin.call("fs.list", {"path": "/"})
    check(entries_of(frames, final) == ["iPhone (00008110)", "iPhone (00008120)"],
          "fs.list / -> duplicate names disambiguated with UDID prefix")
    dev = "/iPhone (00008120)"
    frames, final = plugin.call("fs.list", {"path": dev + "/Docs"})
    check(final.get("error") is None and entries_of(frames, final) ==
          ["[disconnected]", "No device found.txt", "notes.txt"],
          "fs.list Docs -> tricky names listed, symlink hidden, no false disconnect")
    _, final = plugin.call("fs.stat", {"path": dev + "/Docs/No device found.txt"})
    payload = final.get("payload") or {}
    check(final.get("error") is None and payload.get("size") == 25
          and payload.get("isDirectory") is False, "fs.stat 'No device found.txt' -> 25 bytes")

    cases = [("/Docs/No device found.txt", 0, b"payload: No device found\n"),
             ("/Docs/[disconnected]", 0, b"[disconnected]\n"),
             ("/Docs/No device found.txt", 9, b"No device found\n"),
             ("/Docs/notes.txt", 0, b"notes\n")]
    for inner, offset, expected in cases:
        data, opened = read_file(plugin, dev + inner, offset)
        check(data == expected, "openRead/readChunk %s @%d -> exact bytes" % (inner, offset))
    try:
        with open(os.path.join(log, "get-dest")) as fh:
            dest = fh.read().strip()
    except OSError:
        dest = ""
    check(dest.startswith(os.path.join(staging, "tc4-iphone-")) and dest.endswith("/payload"),
          "staged under $XDG_CACHE_HOME/tc4linux-sample-iphone (never /tmp)")
    check(residual_files(staging) == 0, "zero residual staging files after reads")

    _, final = plugin.call("fs.list", {"path": dev + "/Docs/notes.txt"})
    check(err_kind(final) == "failed" and "Not a directory" in final["error"].get("detail", ""),
          "fs.list on a regular file refused")
    frames, final = plugin.call("fs.list", {"path": dev + "/Crash"})
    check(err_kind(final) == "failed" and "disconnected" in final["error"].get("detail", "")
          and not entries_of(frames, final), "mid-listing crash -> disconnect error, no partial list")
    _, final = plugin.call("fs.stat", {"path": dev + "/Docs/escape"})
    check(err_kind(final) == "notFound", "symlink stat refused (notFound)")
    _, final = plugin.call("fs.list", {"path": dev + "/../../etc"})
    check(err_kind(final) == "notFound", "path traversal refused (notFound)")
    check(plugin.close() == 0, "plugin exits 0 on stdin EOF")
    check(residual_files(staging) == 0, "zero residual staging files after exit")


def main():
    if len(sys.argv) > 1:
        bundle = sys.argv[1]
    else:
        out_dir = os.environ.get("OUT_DIR") or os.path.join(
            os.path.expanduser("~"), "Developer", "tc4", "tc4linux-plugins-uat")
        bundle = os.path.join(out_dir, "iPhone.tc4lplugin")
    bundle = os.path.abspath(bundle)
    exe = verify_layout(bundle)
    if exe and os.access(exe, os.X_OK):
        with tempfile.TemporaryDirectory(prefix="uat-000071-") as work:
            try:
                verify_contract(exe, work)
                verify_fake_round_trip(exe, work)
            except (TimeoutError, EOFError, OSError, ValueError, KeyError, TypeError) as exc:
                check(False, "wire session aborted: %r" % (exc,))
    print("%d checks passed, %d failed" % (passes, len(failures)))
    print("RESULT: " + ("PASS" if not failures and passes else "FAIL"))
    return 0 if not failures and passes else 1


if __name__ == "__main__":
    sys.exit(main())
