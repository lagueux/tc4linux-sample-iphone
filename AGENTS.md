# tc4linux-sample-iphone — Repository Guide

## Purpose & Architecture

`lagueux/tc4linux-sample-iphone` is the public, MIT-licensed reference **File System plugin** (`.WFX` equivalent) sample for **tc4linux**. Built on [`lagueux/tc4linux-plugin-sdk`](https://github.com/lagueux/tc4linux-plugin-sdk), it demonstrates browsing an external device (iPhone via Apple File Conduit / `libimobiledevice`) over a subprocess transport while declaring read-only capabilities honestly.

### Current Repository State
- This repository is currently scaffolded with `LICENSE` and root agent configuration files only. No `CMakeLists.txt`, `make-plugin.sh`, source tree, or GitHub Actions workflows are committed yet.
- Initial implementation (blocked on `lagueux/tc4linux-plugin-sdk` `1.0.0`) is tracked in [`lagueux/tc4linux-sample-iphone#1`](https://github.com/lagueux/tc4linux-sample-iphone/issues/1).

### Target Architecture
- **Plugin Role:** Out-of-process read-only `FileSystemPlugin` running on `PluginServer` over the SDK 2 length-prefixed JSON `stdin`/`stdout` wire protocol, mounted at the top of tc4linux's Network drive (`plugin://<id>/`).
- **Clean Layer Separation:**
  - `DeviceTree` (pure): maps connected devices and AFC paths into a browsable virtual tree (photos, videos, Downloads, Books, recordings), unit-testable without physical hardware.
  - `AFCSource`: invokes system-installed `libimobiledevice` CLI tools (`afcclient`, `idevice_id`, `ideviceinfo`) from `PATH` as subprocesses (never bundling cross-distro `.so` binaries inside the `.tcplugin`).
  - `IPhoneFileSystem`: implements `fs.list`, `fs.stat`, `fs.openRead`, `fs.readChunk`, and `fs.closeRead` with `std::stop_token` cancellation and negotiated keep-alives, declaring no write capabilities.
- **Bundle Output:** `make-plugin.sh` assembles an unpacked universal `iPhone.tcplugin/` directory (`Contents/Resources/manifest.json` + `Contents/Linux/iPhone`, optional detached Ed25519 minisign seal, zero symlinks) with output destination configurable via `OUT_DIR`.
- **Stack:** C++23, `Qt6::Core` (no `Qt6::Widgets`), `tc4::pluginsdk` (`1.0.0` via CMake `FetchContent` / `find_package`), CMake >= 3.22, Ninja, Catch2, `x86_64` Linux.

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

This repository does not yet contain `CMakeLists.txt`, `make-plugin.sh`, or `.github/workflows/`. Update this section with the exact verified commands when [`#1`](https://github.com/lagueux/tc4linux-sample-iphone/issues/1) lands.

### Linux Toolchain & Distro Dependencies
- **Compiler & Build Tools:** GCC >= 12 or Clang (C++23), CMake >= 3.22, Ninja
- **Build Dependencies:** `Qt6::Core` (`qt6-base-dev` on Ubuntu 26.04 / `qt6-qtbase-devel` on Fedora 43), `lagueux/tc4linux-plugin-sdk` `1.0.0` (`FetchContent` / `find_package`), Catch2
- **Runtime Device Tools (for live iPhone browsing):**
  - Ubuntu 26.04: `sudo apt install libimobiledevice-utils usbmuxd`
  - Fedora 43: `sudo dnf install libimobiledevice-utils usbmuxd`
- **CI:** No GitHub Actions workflows are configured yet.

### Expected Build, Test & Packaging Workflow (once `#1` lands)
```sh
cmake -S . -B build -G Ninja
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
- **System CLI subprocesses only:** Invoke `afcclient`, `idevice_id`, and `ideviceinfo` from `PATH`; never bundle cross-distro `.so` libraries inside `iPhone.tcplugin/`. When tools or `usbmuxd` are missing, return a clear, actionable error naming `libimobiledevice-utils` and `usbmuxd`.
- **Hardware-free test suite:** Keep `DeviceTree` pure and `AFCSource` mockable so all Catch2 unit and wire tests pass without physical iPhone hardware attached.
- **Wire & stdout discipline:** Never write logs to `stdout` (reserved exclusively for SDK 2 wire frames; log to `stderr`); honor `std::stop_token` cancellation and negotiated keep-alives.
- **Symlink-free `.tcplugin` bundle:** `iPhone.tcplugin/` must contain only regular files and directories (`Contents/Resources/manifest.json` and owner-executable `Contents/Linux/iPhone`); `tc4linux` rejects any bundle containing symlinks or special files.
