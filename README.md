# tc4linux iPhone Plugin (File System Sample)

A reference MIT-licensed **File System plugin** (`.WFX` equivalent) for **tc4linux**, built on [`lagueux/tc4linux-plugin-sdk`](https://github.com/lagueux/tc4linux-plugin-sdk) (Wire SDK 2). A connected iPhone or iPad appears at the top of tc4linux's Network drive (`plugin://com.tc4linux.sample.iphone/`) as a browsable location — photos (`DCIM`), videos, `Downloads`, `Books`, recordings — and its files copy out with **F5** like any other files.

The plugin deliberately declares **zero write capabilities** (`fileSystemCapabilities == 0`) by inheriting only `FileSystemPlugin` (none of `WritableFileSystem`, `DeletableFileSystem`, `DirectoryCreatingFileSystem`, `RenamableFileSystem`, or `ResumableFileSystem`). tc4linux disables mutating commands cleanly rather than offering and failing them.

## Runtime Setup (Live iPhone Browsing)

Unlike macOS, Linux plugin bundles never ship cross-distro `.so` binaries inside `.tc4lplugin`. Instead, `iPhone.tc4lplugin` invokes the distro-packaged `libimobiledevice` CLI utilities (`afcclient`, `idevice_id`, `ideviceinfo`) from `PATH`.

### Install `libimobiledevice-utils` and `usbmuxd`

- **Ubuntu 26.04 LTS:**
  ```sh
  sudo apt update
  sudo apt install libimobiledevice-utils usbmuxd
  sudo systemctl enable --now usbmuxd
  ```
- **Fedora 43:**
  ```sh
  sudo dnf install libimobiledevice-utils usbmuxd
  sudo systemctl enable --now usbmuxd
  ```

> **Note:** `afcclient` was introduced in `libimobiledevice` `1.4.0` (shipped in Ubuntu 26.04 and Fedora 43). Older distributions shipping `libimobiledevice` `1.3.0` do not include `afcclient`; when any required tool or `usbmuxd` is missing, the plugin returns an actionable error message naming `libimobiledevice-utils` and `usbmuxd`.

### Pairing and Trusting Your iPhone

1. Connect the iPhone or iPad via USB and unlock the screen.
2. Tap **Trust This Computer** when prompted on the device (or trigger pairing manually):
   ```sh
   idevicepair pair
   ```
3. Verify the device is visible to `libimobiledevice`:
   ```sh
   idevice_id -l
   ideviceinfo -k DeviceName
   ```
4. Once paired, AFC browsing continues to work even while the device screen is locked.

## Building, Testing & Packaging

Building and running the entire Catch2 test suite require **neither** physical iPhone hardware **nor** `libimobiledevice-utils` installed — only CMake (`>= 3.22`), Ninja, a C++23 compiler (GCC `>= 12` or Clang), and `Qt6::Core` (`qt6-base-dev` / `qt6-qtbase-devel`).

```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

### Assembling `iPhone.tc4lplugin`

```sh
./make-plugin.sh              # Release build (default)
./make-plugin.sh debug        # Debug build
OUT_DIR=/path/to/out ./make-plugin.sh
```

By default `make-plugin.sh` installs the unpacked, symlink-free bundle to `$HOME/Developer/tc4/tc4linux-plugins-uat/iPhone.tc4lplugin` (override via `OUT_DIR`).

To add an optional detached Ed25519 [minisign](https://jedisct1.github.io/minisign/) seal (`Contents/CHECKSUMS` + `Contents/CHECKSUMS.minisig`):

```sh
MINISIGN_KEY=~/.minisign/publisher.key ./make-plugin.sh
```

Install the resulting `iPhone.tc4lplugin` folder in tc4linux's **Configuration ▸ Plugins** dialog, enable it, and open the **Network** drive to see **iPhone**.

## Architecture Walkthrough

- [`src/device_tree.hpp`](src/device_tree.hpp) / [`src/device_tree.cpp`](src/device_tree.cpp) — Pure virtual path and device-naming layer (`DevicePath::split`, traversal rejection, UDID allowlist validation, duplicate device-name disambiguation, and `DeviceItem` -> wire `Entry` conversion).
- [`src/afc_listing.hpp`](src/afc_listing.hpp) / [`src/afc_listing.cpp`](src/afc_listing.cpp) — Pure parser and error classifier for `afcclient ls -l` output, `afcclient info` JSON, ANSI escape stripping, symlink/zeroed-stat filtering, silent exit-0 `Error:` detection, and whole-line `[disconnected]` detection.
- [`src/staging.hpp`](src/staging.hpp) / [`src/staging.cpp`](src/staging.cpp) — Disk-backed transfer staging under `${XDG_CACHE_HOME:-$HOME/.cache}/tc4linux-sample-iphone/` (never RAM-backed `/tmp`), `statvfs` space pre-check, `fstat` size-equality verification, crash-safe `unlink`-after-open so zero bytes remain on disk even after `SIGKILL`, and multi-instance `flock`-aware startup stale-directory sweep.
- [`src/afc_source.hpp`](src/afc_source.hpp) / [`src/afc_source.cpp`](src/afc_source.cpp) — `AFCSource` transport seam, `PosixProcessRunner` (direct `posix_spawn` with zero shell invocation, `/dev/null` stdin + `addclosefrom_np(3)` fd hygiene, `LC_ALL=C`/`TZ=UTC`/`NO_COLOR=1`, process-group `SIGTERM`/`SIGKILL` teardown, `eventfd` `std::stop_token` wakeup), and `CliAFCSource` with per-method timeout budgets (`fs.stat` `< 25 s`, `fs.list` 15 s inactivity / 150 s cap, pre-flight `idevice_id -l` presence check, and unbounded progressing downloads governed by the 90 s no-growth stall watchdog).
- [`src/iphone_file_system.hpp`](src/iphone_file_system.hpp) / [`src/iphone_file_system.cpp`](src/iphone_file_system.cpp) — Read-only `FileSystemPlugin` implementation (`fs.list`, `fs.stat`, `fs.openRead`/`readChunk`/`closeRead`) with negotiated keep-alive progress reporting and `std::stop_token` cancellation.
- [`src/main.cpp`](src/main.cpp) — Wires `PluginServer` with `IPhoneFileSystem` over `stdin`/`stdout`.

## License

MIT. See [LICENSE](LICENSE).
