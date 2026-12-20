# tc4linux-sample-iphone — Repository Guide

## Purpose & Architecture

`lagueux/tc4linux-sample-iphone` is the public, MIT-licensed reference **File System plugin** (`.WFX` equivalent) sample for **tc4linux**. Built on [`lagueux/tc4linux-plugin-sdk`](https://github.com/lagueux/tc4linux-plugin-sdk), it demonstrates browsing an external device (iPhone via Apple File Conduit / `libimobiledevice`) over a subprocess transport while declaring read-only capabilities honestly.

### Architecture
- **Plugin Role:** Out-of-process read-only `FileSystemPlugin` running on `PluginServer` over the SDK 2 length-prefixed JSON `stdin`/`stdout` wire protocol, mounted at the top of tc4linux's Network drive (`plugin://com.tc4linux.sample.iphone/`).
- **Clean Layer Separation (`iphone_kit` static library + `iPhone` executable):**
  - `DeviceTree` (`src/device_tree.*`): pure virtual namespace mapping connected devices (with UDID validation and duplicate-name disambiguation) and AFC paths, 100% unit-testable without hardware.
  - `AFCListing` (`src/afc_listing.*`): pure parser and error classifier for `afcclient ls -l` / `info` output, handling silent exit-0 `Error:` lines, whole-line `[disconnected]`, ANSI escape stripping, symlink skipping, and zeroed failed-stat rows.
  - `Staging` (`src/staging.*`): disk-backed staging under `${XDG_CACHE_HOME:-$HOME/.cache}/tc4linux-sample-iphone/` (never `tmpfs` `/tmp`), `statvfs` space pre-check, `fstat` size-equality check, immediate `unlink`-after-open, and `flock`-guarded startup stale-dir sweep.
  - `AFCSource` (`src/afc_source.*`): mockable `AFCSource` + `ProcessRunner` seams with `PosixProcessRunner` (`posix_spawn` without shell, `/dev/null` stdin, `addclosefrom_np(3)`, `LC_ALL=C`/`TZ=UTC`/`NO_COLOR=1`, process-group teardown, `eventfd` `std::stop_token` wakeup) and `CliAFCSource` driving system `idevice_id`, `ideviceinfo`, and `afcclient` from `PATH`.
  - `IPhoneFileSystem` (`src/iphone_file_system.*`): read-only `FileSystemPlugin` (`fileSystemCapabilitiesOf == 0`) implementing `list`, `stat`, and pull-based `openRead`/`readChunk`/`closeRead` with negotiated keep-alives and `std::stop_token` cancellation.
- **Bundle Output:** `make-plugin.sh` assembles an unpacked symlink-free `iPhone.tc4lplugin/` directory (`Contents/Resources/manifest.json` + `Contents/Linux/iPhone`, mode `0755`, optional detached Ed25519 minisign seal via `MINISIGN_KEY`, zero symlinks, zero bundled `.so` files) with output destination configurable via `OUT_DIR` (default `$HOME/Developer/tc4/tc4linux-plugins-uat`).
- **Stack:** C++23, `Qt6::Core` (no `Qt6::Widgets`), `tc4::pluginsdk` (`1.0.0` via CMake `find_package` / commit-pinned `FetchContent`), CMake >= 3.22, Ninja, Catch2 v3, `x86_64` Linux.

## Links

- **Repository:** https://github.com/lagueux/tc4linux-sample-iphone
- **GitHub Project Kanban Board:** https://github.com/users/lagueux/projects/13 (`tc4linux-sdk`)
- **Product Binder:** https://github.com/lagueux/tc4binder
  - Master specification: https://github.com/lagueux/tc4binder/blob/main/tc4--specs.md
  - Linux Plugin System specification (§6): https://github.com/lagueux/tc4binder/blob/main/tc4linux/tc4linux--specs.md#6-plugins
    - §6.1 The wire (`#61-the-wire`), §6.2 Bundle layout (`#62-bundle-layout`), §6.5 File system adapter & Network roots (`#65-the-four-adapters`)
- **Plugin SDK:** https://github.com/lagueux/tc4linux-plugin-sdk
- **Reference macOS Sample:** https://github.com/lagueux/tc4mac-sample-iphone

## Build, Test & Preflight Commands

### Linux Toolchain & Distro Dependencies
- **Compiler & Build Tools:** GCC >= 12 or Clang (C++23), CMake >= 3.22, Ninja
- **Build Dependencies:** `Qt6::Core` (`qt6-base-dev` on Ubuntu / `qt6-qtbase-devel` on Fedora), `lagueux/tc4linux-plugin-sdk` `1.0.0` (`find_package` / `FetchContent`), Catch2 v3 (`find_package` / `FetchContent`)
- **Runtime Device Tools (for live iPhone browsing only — not required to build or run tests):**
  - Ubuntu 26.04: `sudo apt install libimobiledevice-utils usbmuxd`
  - Fedora 43: `sudo dnf install libimobiledevice-utils usbmuxd`
- **CI:** `.github/workflows/ci.yml` runs on GitHub-hosted `ubuntu-24.04` (GCC + `shellcheck` + `make-plugin.sh` smoke + stale-seal check, Clang, ASan+UBSan, TSan).

### Verified Build, Test & Packaging Workflow
```sh
cmake -S . -B build -G Ninja -DTC4_SAMPLE_IPHONE_WERROR=ON
cmake --build build
ctest --test-dir build --output-on-failure
./make-plugin.sh
```

## Hard Invariants

- **No AI attribution lines:** Never include AI attribution anywhere in commits, PR titles, PR bodies, code, or docs (no AI co-author trailers or tool-attribution footers).
- **Squash-merge only:** Pull requests merge into `main` by squash-merge only.
- **Red -> Green regression test on bug fixes:** Every bug fix must add a regression test proven to fail before the fix and pass after.
- **Never commit secrets:** Never commit tokens, credentials, private signing keys, device pairing records, or `.env`/`.env.local` files.
- **Never run `git clean -x` or `git clean -X`:** They destroy gitignored local tooling directories (`.claude/`, `.codex/`).
- **Public MIT hygiene:** Keep all code, tests, and docs suitable for public MIT distribution; never commit proprietary `tc4linux` internals or machine-specific local paths.
- **Honest read-only capabilities:** Declare zero write/delete/mkdir/rename capabilities in the handshake so `tc4linux` disables mutating actions cleanly rather than offering and failing.
- **System CLI subprocesses only:** Invoke `afcclient`, `idevice_id`, and `ideviceinfo` from `PATH`; never bundle cross-distro `.so` libraries inside `iPhone.tc4lplugin/`. When tools or `usbmuxd` are missing, return a clear, actionable error naming `libimobiledevice-utils` and `usbmuxd`.
- **Hardware-free test suite:** Keep `DeviceTree` and `AFCListing` pure and `AFCSource`/`ProcessRunner`/`DiskSpaceChecker` mockable so all Catch2 unit and wire tests pass without physical iPhone hardware or `libimobiledevice-utils` installed.
- **Wire & stdout discipline:** Never write logs to `stdout` (reserved exclusively for SDK 2 wire frames; log to `stderr`); honor `std::stop_token` cancellation and negotiated keep-alives.
- **Symlink-free `.tc4lplugin` bundle:** `iPhone.tc4lplugin/` must contain only regular files and directories (`Contents/Resources/manifest.json` and owner-executable `Contents/Linux/iPhone`); `tc4linux` rejects any bundle containing symlinks or special files.
