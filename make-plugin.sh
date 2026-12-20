#!/usr/bin/env bash
# Builds the iPhone AFC file system plugin and installs an unpacked, symlink-free
# iPhone.tc4lplugin bundle into $OUT_DIR (defaults to $HOME/Developer/tc4/tc4linux-plugins-uat).
#
# Usage:
#   ./make-plugin.sh            # Release build (default)
#   ./make-plugin.sh debug      # Debug build
#   OUT_DIR=/tmp/out ./make-plugin.sh
#   MINISIGN_KEY=~/.minisign/plugin.key ./make-plugin.sh
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
MODE="${1:-release}"
case "$MODE" in
  release|Release)
    CMAKE_BUILD_TYPE="Release"
    BUILD_DIR="${SCRIPT_DIR}/build/release"
    ;;
  debug|Debug)
    CMAKE_BUILD_TYPE="Debug"
    BUILD_DIR="${SCRIPT_DIR}/build/debug"
    ;;
  *)
    echo "Usage: $0 [release|debug]" >&2
    exit 2
    ;;
esac

OUT_DIR="${OUT_DIR:-${HOME}/Developer/tc4/tc4linux-plugins-uat}"
if [ -z "$OUT_DIR" ]; then
  echo "error: OUT_DIR must not be empty" >&2
  exit 1
fi

cmake -S "$SCRIPT_DIR" -B "$BUILD_DIR" -G Ninja \
  -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
  -DTC4_SAMPLE_IPHONE_BUILD_TESTS=OFF
cmake --build "$BUILD_DIR" --target iPhone

BUILT_BUNDLE="${BUILD_DIR}/iPhone.tc4lplugin"
if [ ! -f "${BUILT_BUNDLE}/Contents/Resources/manifest.json" ] || \
   [ ! -x "${BUILT_BUNDLE}/Contents/Linux/iPhone" ]; then
  echo "error: expected built bundle under ${BUILT_BUNDLE}" >&2
  exit 1
fi

mkdir -p -- "$OUT_DIR"
RESOLVED_OUT_DIR="$(cd -- "$OUT_DIR" && pwd)"
DEST="${RESOLVED_OUT_DIR}/iPhone.tc4lplugin"

case "$DEST" in
  ""|"/"|"iPhone.tc4lplugin")
    echo "error: refusing unsafe destination path '${DEST}'" >&2
    exit 1
    ;;
  */iPhone.tc4lplugin)
    ;;
  *)
    echo "error: destination must end with /iPhone.tc4lplugin (got '${DEST}')" >&2
    exit 1
    ;;
esac

if [ -L "$DEST" ]; then
  echo "error: refusing to replace symbolic link at '${DEST}'" >&2
  exit 1
fi

STAGE="$(mktemp -d "${RESOLVED_OUT_DIR}/.iPhone.tc4lplugin.stage.XXXXXX")"
cleanup() {
  if [ -n "${STAGE:-}" ] && [ -e "$STAGE" ]; then
    rm -rf -- "$STAGE"
  fi
}
trap cleanup EXIT

chmod 0755 "$STAGE"
mkdir -p -- "${STAGE}/Contents/Linux" "${STAGE}/Contents/Resources"
cp -- "${BUILT_BUNDLE}/Contents/Resources/manifest.json" "${STAGE}/Contents/Resources/manifest.json"
cp -- "${BUILT_BUNDLE}/Contents/Linux/iPhone" "${STAGE}/Contents/Linux/iPhone"
chmod 0644 "${STAGE}/Contents/Resources/manifest.json"
chmod 0755 "${STAGE}/Contents/Linux/iPhone"

# Ensure no stale seal files ever carry over into an unsigned build.
rm -f -- "${STAGE}/Contents/CHECKSUMS" "${STAGE}/Contents/CHECKSUMS.minisig"

# Optional detached Ed25519 minisign seal when MINISIGN_KEY is provided.
if [ -n "${MINISIGN_KEY:-}" ]; then
  if ! command -v minisign >/dev/null 2>&1; then
    echo "error: MINISIGN_KEY is set, but 'minisign' was not found in PATH" >&2
    exit 1
  fi
  if [ ! -f "$MINISIGN_KEY" ]; then
    echo "error: MINISIGN_KEY file not found: ${MINISIGN_KEY}" >&2
    exit 1
  fi

  # Bundle-root relative paths, LC_ALL=C byte-sorted, excluding Contents/CHECKSUMS*.
  (
    cd -- "$STAGE"
    find Contents -type f \
      ! -path 'Contents/CHECKSUMS' \
      ! -path 'Contents/CHECKSUMS.minisig' \
      -print0 \
      | LC_ALL=C sort -z \
      | xargs -0 sha256sum
  ) > "${STAGE}/Contents/CHECKSUMS"

  SIGN_ARGS=(-S -s "$MINISIGN_KEY" -m "${STAGE}/Contents/CHECKSUMS" -x "${STAGE}/Contents/CHECKSUMS.minisig")
  if [ -n "${MINISIGN_TRUSTED_COMMENT:-}" ]; then
    SIGN_ARGS+=(-t "$MINISIGN_TRUSTED_COMMENT")
  fi
  minisign "${SIGN_ARGS[@]}"
  echo "Sealed bundle with minisign key: ${MINISIGN_KEY}"
fi

# Verify bundle invariants: regular files and directories only, zero symlinks, zero .so files.
NON_REGULAR="$(find "$STAGE" ! -type d ! -type f)"
if [ -n "$NON_REGULAR" ]; then
  echo "error: bundle contains symlinks or special files:" >&2
  echo "$NON_REGULAR" >&2
  exit 1
fi
BUNDLED_SO="$(find "$STAGE" -type f -name '*.so*')"
if [ -n "$BUNDLED_SO" ]; then
  echo "error: bundle must not contain shared libraries:" >&2
  echo "$BUNDLED_SO" >&2
  exit 1
fi

rm -rf -- "$DEST"
mv -- "$STAGE" "$DEST"
STAGE=""

echo "Installed bundle (${CMAKE_BUILD_TYPE}): ${DEST}"
