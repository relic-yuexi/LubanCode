#!/usr/bin/env bash
# Version- and SHA-256-pinned sccache bootstrap (pure shell, zero Node/Python).
# Works identically on GitHub Actions windows-latest (Git Bash), macos-latest,
# ubuntu-latest, and inside quay.io/pypa/manylinux_2_28 containers.
#
# Usage:
#   bash scripts/setup_sccache.sh --platform <windows-x64|macos-arm64|macos-x64|linux-x64> \
#     [--bin-dir DIR] [--cache-dir DIR] [--max-size SIZE]
#
# Prints the CMake-ready path to sccache[.exe] on stdout (forward slashes on
# Windows via cygpath -m so CMake/Ninja accept it unescaped) and exports
# SCCACHE_DIR / SCCACHE_CACHE_SIZE into GITHUB_ENV + GITHUB_PATH when running
# in GitHub Actions.

set -euo pipefail

VERSION="v0.10.0"
PLATFORM=""
BIN_DIR=""
CACHE_DIR=""
MAX_SIZE="2G"

while [ $# -gt 0 ]; do
  case "$1" in
    --platform)  PLATFORM="$2"; shift 2 ;;
    --bin-dir)   BIN_DIR="$2"; shift 2 ;;
    --cache-dir) CACHE_DIR="$2"; shift 2 ;;
    --max-size)  MAX_SIZE="$2"; shift 2 ;;
    *) echo "usage: $0 --platform <windows-x64|macos-arm64|macos-x64|linux-x64> [--bin-dir DIR] [--cache-dir DIR] [--max-size SIZE]" >&2; exit 2 ;;
  esac
done

case "$PLATFORM" in
  windows-x64)
    TRIPLE="x86_64-pc-windows-msvc"
    SHA256="0d499d0f73fa575f805df014af6ece49b840195fb7de0c552230899d77186ceb"
    EXE_NAME="sccache.exe"
    ;;
  macos-arm64)
    TRIPLE="aarch64-apple-darwin"
    SHA256="5aba39252e2efa26bd76144f87ac59787d60fe567ab785e27e2a8c8190892eac"
    EXE_NAME="sccache"
    ;;
  macos-x64)
    TRIPLE="x86_64-apple-darwin"
    SHA256="6d4a77802ec83607478df7b6338be28171e65e58a38a49497ebec1fbb300fce4"
    EXE_NAME="sccache"
    ;;
  linux-x64)
    TRIPLE="x86_64-unknown-linux-musl"
    SHA256="1fbb35e135660d04a2d5e42b59c7874d39b3deb17de56330b25b713ec59f849b"
    EXE_NAME="sccache"
    ;;
  *)
    echo "setup-sccache: unsupported --platform '$PLATFORM'" >&2
    exit 2
    ;;
esac

if [ -z "$BIN_DIR" ]; then
  BIN_DIR="${RUNNER_TEMP:-/tmp}/sccache-bin"
fi
if [ -z "$CACHE_DIR" ]; then
  CACHE_DIR="${RUNNER_TEMP:-/tmp}/sccache-cache"
fi

mkdir -p "$BIN_DIR" "$CACHE_DIR"
TARGET_BIN="$BIN_DIR/$EXE_NAME"

if [ ! -x "$TARGET_BIN" ] && [ ! -f "$TARGET_BIN" ]; then
  ARCHIVE_STEM="sccache-${VERSION}-${TRIPLE}"
  ARCHIVE_NAME="${ARCHIVE_STEM}.tar.gz"
  URL="https://github.com/mozilla/sccache/releases/download/${VERSION}/${ARCHIVE_NAME}"
  TMP_DIR="$(mktemp -d)"
  trap 'rm -rf "$TMP_DIR"' EXIT

  curl -fsSL --retry 3 -o "$TMP_DIR/$ARCHIVE_NAME" "$URL"
  ACTUAL_SHA="$(sha256sum "$TMP_DIR/$ARCHIVE_NAME" | awk '{print $1}')"
  if [ "$ACTUAL_SHA" != "$SHA256" ]; then
    echo "setup-sccache: sha256 mismatch for $ARCHIVE_NAME: expected $SHA256, got $ACTUAL_SHA" >&2
    exit 1
  fi

  tar xzf "$TMP_DIR/$ARCHIVE_NAME" -C "$TMP_DIR"
  cp "$TMP_DIR/$ARCHIVE_STEM/$EXE_NAME" "$TARGET_BIN"
  if [ "$PLATFORM" != "windows-x64" ]; then
    chmod +x "$TARGET_BIN"
  fi
fi

"$TARGET_BIN" --version >&2

if [ "$PLATFORM" = "windows-x64" ] && command -v cygpath >/dev/null 2>&1; then
  NATIVE_BIN_DIR="$(cygpath -w "$BIN_DIR")"
  NATIVE_CACHE_DIR="$(cygpath -w "$CACHE_DIR")"
  CMAKE_BIN_PATH="$(cygpath -m "$TARGET_BIN")"
else
  NATIVE_BIN_DIR="$(cd "$BIN_DIR" && pwd)"
  NATIVE_CACHE_DIR="$(cd "$CACHE_DIR" && pwd)"
  CMAKE_BIN_PATH="$NATIVE_BIN_DIR/$EXE_NAME"
fi

if [ -n "${GITHUB_PATH:-}" ]; then
  echo "$NATIVE_BIN_DIR" >> "$GITHUB_PATH"
fi
if [ -n "${GITHUB_ENV:-}" ]; then
  echo "SCCACHE_DIR=$NATIVE_CACHE_DIR" >> "$GITHUB_ENV"
  echo "SCCACHE_CACHE_SIZE=$MAX_SIZE" >> "$GITHUB_ENV"
  echo "SCCACHE_BIN=$CMAKE_BIN_PATH" >> "$GITHUB_ENV"
fi

printf '%s\n' "$CMAKE_BIN_PATH"
