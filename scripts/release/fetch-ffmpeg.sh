#!/usr/bin/env bash
# ============================================================================
# Mivara (幻屏) — fetch the pinned LGPL FFmpeg shared build
# ============================================================================
# Downloads FFmpeg-Builds' LGPL-3.0-or-later shared build (no x264/x265) and
# unpacks include/, lib/ and bin/ into $(FFMPEG_LGPL_DIR) (default
# tmp/ffmpeg-lgpl). The exact release and SHA-256 are pinned below so every
# platform builds against the same LGPL-only libraries; never replace this
# with the MSYS2/distro FFmpeg packages (their builds enable GPL codecs).
#
# Usage:
#   bash scripts/release/fetch-ffmpeg.sh            # fetch if missing/outdated
#   bash scripts/release/fetch-ffmpeg.sh --force    # re-download
#   PROXY=http://127.0.0.1:7897 bash scripts/release/fetch-ffmpeg.sh
#
# Environment:
#   FFMPEG_LGPL_DIR   destination (default <repo>/tmp/ffmpeg-lgpl)
#   PROXY             optional fallback proxy (curl_net)
# ============================================================================
set -euo pipefail

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib.sh"

FFMPEG_BUILD_TAG="autobuild-2026-12-23-12-40"
FFMPEG_BUILD_REV="n9.1-56-ge31618adba"
FFMPEG_LGPL_DIR="${FFMPEG_LGPL_DIR:-$ROOT/tmp/ffmpeg-lgpl}"

FORCE=0
[ "${1:-}" = "--force" ] && FORCE=1

case "$(uname -s 2>/dev/null)" in
  MINGW*|MSYS*|CYGWIN*)
    FFMPEG_ASSET="ffmpeg-${FFMPEG_BUILD_REV}-win64-lgpl-shared-9.1.zip"
    FFMPEG_SHA256="34a0ddaa6fb0332271b75da9f5f8cc75a08155990e5be2786678d6719e08a926"
    FFMPEG_ARCHIVE_KIND="zip"
    ;;
  Linux)
    case "$(uname -m)" in
      x86_64|amd64)
        FFMPEG_ASSET="ffmpeg-${FFMPEG_BUILD_REV}-linux64-lgpl-shared-9.1.tar.xz"
        FFMPEG_SHA256="3bd39e919eb166ef6be27392a93ad5a1421a774b372004a4d01183d697bac2c6"
        ;;
      aarch64|arm64)
        FFMPEG_ASSET="ffmpeg-${FFMPEG_BUILD_REV}-linuxarm64-lgpl-shared-9.1.tar.xz"
        FFMPEG_SHA256="90f3fbddfb3d96cdc3181324b5eb95825e4fa3801e04f6779666d7b9c0c93b7e"
        ;;
      *)
        die "不支持的 Linux 架构: $(uname -m)（LGPL FFmpeg 包只有 x86_64 / aarch64）"
        ;;
    esac
    FFMPEG_ARCHIVE_KIND="tarxz"
    ;;
  *)
    die "此脚本只支持 Windows (MSYS2) 与 Linux；macOS 需自行提供 LGPL FFmpeg 共享库并设置 FFMPEG_LGPL_DIR"
    ;;
esac

FFMPEG_URL="https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/${FFMPEG_BUILD_TAG}/${FFMPEG_ASSET}"
FFMPEG_MARKER="$FFMPEG_LGPL_DIR/.ffmpeg-lgpl"

ffmpeg_ready() {
  [ -f "$FFMPEG_LGPL_DIR/include/libavcodec/avcodec.h" ] || return 1
  [ -d "$FFMPEG_LGPL_DIR/lib" ] || return 1
  [ -f "$FFMPEG_MARKER" ] || return 1
  grep -qx "$FFMPEG_ASSET" "$FFMPEG_MARKER" || return 1
  grep -qx "$FFMPEG_SHA256" "$FFMPEG_MARKER" || return 1
  if [ "$FFMPEG_ARCHIVE_KIND" = "zip" ]; then
    [ -f "$FFMPEG_LGPL_DIR/bin/avcodec-63.dll" ] || [ -f "$FFMPEG_LGPL_DIR/bin/avcodec-*.dll" ] || return 1
  else
    ls "$FFMPEG_LGPL_DIR"/lib/libavcodec.so.* >/dev/null 2>&1 || return 1
  fi
  return 0
}

if [ "$FORCE" = 0 ] && ffmpeg_ready; then
  ok "LGPL FFmpeg 已就绪: $FFMPEG_LGPL_DIR（$FFMPEG_BUILD_REV）"
  exit 0
fi

step "下载 LGPL FFmpeg 共享构建（$FFMPEG_BUILD_REV）"
mkdir -p "$(dirname "$FFMPEG_LGPL_DIR")" "$ROOT/tmp"
ARCHIVE="$ROOT/tmp/ffmpeg-lgpl-download-${FFMPEG_BUILD_REV}.${FFMPEG_ARCHIVE_KIND}"
rm -f "$ARCHIVE"
curl_net -fsSL -o "$ARCHIVE" "$FFMPEG_URL" || die "下载 FFmpeg LGPL 包失败: $FFMPEG_URL（可设置 PROXY / HTTPS_PROXY）"

if command -v sha256sum >/dev/null 2>&1; then
  GOT_SHA="$(sha256sum "$ARCHIVE" | awk '{print $1}')"
else
  GOT_SHA="$(shasum -a 256 "$ARCHIVE" | awk '{print $1}')"
fi
[ "$GOT_SHA" = "$FFMPEG_SHA256" ] || {
  rm -f "$ARCHIVE"
  die "FFmpeg LGPL 包 SHA-256 不匹配（期望 $FFMPEG_SHA256，实际 $GOT_SHA）"
}
ok "SHA-256 匹配: $FFMPEG_SHA256"

STAGE="$(mktemp -d "${TMPDIR:-/tmp}/mivara-ffmpeg.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT
if [ "$FFMPEG_ARCHIVE_KIND" = "zip" ]; then
  if command -v unzip >/dev/null 2>&1; then
    unzip -q "$ARCHIVE" -d "$STAGE"
  else
    (cd "$STAGE" && "$(python_bin)" -m zipfile -e "$ARCHIVE" .)
  fi
else
  tar -xJf "$ARCHIVE" -C "$STAGE" || die "解压 FFmpeg LGPL 包失败（需要 tar + xz）"
fi
rm -f "$ARCHIVE"

INNER="$(find "$STAGE" -mindepth 1 -maxdepth 1 -type d | head -n 1)"
[ -n "$INNER" ] && [ -f "$INNER/include/libavcodec/avcodec.h" ] \
  || die "FFmpeg LGPL 包解压后找不到 include/libavcodec/avcodec.h"
grep -q "LESSER GENERAL PUBLIC LICENSE" "$INNER/LICENSE.txt" 2>/dev/null \
  || die "FFmpeg LGPL 包缺少 LGPL LICENSE.txt"
if ls "$INNER"/bin/*x264* "$INNER"/lib/*x264* >/dev/null 2>&1; then
  die "FFmpeg LGPL 包中出现了 x264（GPL）组件，拒绝使用"
fi
if ls "$INNER"/bin/*x265* "$INNER"/lib/*x265* >/dev/null 2>&1; then
  die "FFmpeg LGPL 包中出现了 x265（GPL）组件，拒绝使用"
fi

rm -rf "$FFMPEG_LGPL_DIR"
mkdir -p "$FFMPEG_LGPL_DIR"
shopt -s dotglob nullglob
mv "$INNER"/* "$FFMPEG_LGPL_DIR"/
shopt -u dotglob nullglob
printf '%s\n%s\n' "$FFMPEG_ASSET" "$FFMPEG_SHA256" > "$FFMPEG_MARKER"
ok "LGPL FFmpeg 已解压到 $FFMPEG_LGPL_DIR"
echo "    FFMPEG_LGPL_DIR=$FFMPEG_LGPL_DIR"
