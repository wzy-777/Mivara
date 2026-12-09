#!/usr/bin/env bash
# ============================================================================
# Mivara (幻屏) — generate, sign and verify dist/latest.json
# ============================================================================
# Builds the signed update manifest from the fixed-name assets already in
# dist/, signs it with the offline Ed25519 key, verifies the result with the
# pinned public key, and (optionally) copies it into a mivara.link checkout.
#
# Usage:
#   bash scripts/release/manifest.sh <ver>
#   MIVARA_UPDATE_KEY=/path/to/update-signing.key bash scripts/release/manifest.sh 0.13.0
#
# Environment:
#   MIVARA_UPDATE_KEY       secret key (default ~/.config/mivara/update-signing.key)
#   MIVARA_MIN_SUPPORTED    optional bare version for "required" updates
#   MIVARA_UPDATE_NOTES     optional short notes string (<=4000 bytes)
#   MIVARA_SITE_DIR         optional mivara.link checkout; copies into downloads/
#
# The manifest lists both the GitHub release URL and the mivara.link mirror for
# every asset. Both are inside the signed file; the client may try either and
# must still match the signed SHA-256/size.
# ============================================================================
set -euo pipefail

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib.sh"

manifest_platforms() {
  local ver="$1" tag="v$1" entries="" sep=""
  add_platform() {
    local key="$1" file="$2" versioned="$3"
    # Require this release's versioned artifact as well; a leftover fixed-name
    # file from an earlier release must never enter the manifest.
    [ -f "$file" ] && [ -f "$versioned" ] || return 0
    cmp -s "$file" "$versioned" || die "固定名与版本名文件不一致: $file"
    local hash size
    hash="$(sha256sum "$file" | awk '{print $1}')"
    size="$(stat -c %s "$file" 2>/dev/null || wc -c < "$file")"
    size="$(printf '%s' "$size" | tr -d '[:space:]')"
    [ "${#hash}" -eq 64 ] || die "哈希长度异常: $file"
    case "$hash" in *[!0-9a-f]*) die "哈希格式异常: $file" ;; esac
    case "$size" in *[!0-9]*|'') die "文件大小异常: $file" ;; esac
    [ "$size" -gt 0 ] || die "文件为空: $file"
    local name
    name="$(basename "$file")"
    entries+="${sep}\"${key}\":{\"urls\":[\"https://github.com/${REPO_SLUG}/releases/download/${tag}/${name}\",\"https://mivara.link/downloads/${name}\"],\"sha256\":\"${hash}\",\"size\":${size}}"
    sep=","
  }
  add_platform windows-x86_64  "$ROOT/dist/Mivara-Setup.exe" \
                               "$ROOT/dist/Mivara-Setup-${ver}.exe"
  add_platform linux-x86_64    "$ROOT/dist/Mivara-linux-x86_64.tar.gz" \
                               "$ROOT/dist/Mivara-linux-x86_64-${ver}.tar.gz"
  add_platform linux-aarch64   "$ROOT/dist/Mivara-linux-aarch64.tar.gz" \
                               "$ROOT/dist/Mivara-linux-aarch64-${ver}.tar.gz"
  add_platform linux-amd64-deb "$ROOT/dist/Mivara-linux-amd64.deb" \
                               "$ROOT/dist/mivara_${ver}_amd64.deb"
  add_platform linux-arm64-deb "$ROOT/dist/Mivara-linux-arm64.deb" \
                               "$ROOT/dist/mivara_${ver}_arm64.deb"
  printf '%s' "$entries"
}

manifest_stage() {
  local ver="${1:-$(read_version)}"
  validate_version "$ver"
  require_repo
  local tag="v$ver"
  local key="${MIVARA_UPDATE_KEY:-$HOME/.config/mivara/update-signing.key}"
  [ -f "$key" ] || die "找不到更新签名私钥: $key（设置 MIVARA_UPDATE_KEY）"
  [ -f "$ROOT/src/update/update_pubkey.h" ] || die "缺少 src/update/update_pubkey.h（先运行 update-keygen.sh）"

  build_sign_tool

  local out="$ROOT/dist/latest.json"
  local sig="$out.minisig"
  local tmp="$out.tmp"
  mkdir -p "$ROOT/dist"

  local entries
  entries="$(manifest_platforms "$ver")"
  [ -n "$entries" ] || die "dist/ 里没有任何可发布资产（先打包）"

  local min="${MIVARA_MIN_SUPPORTED:-}"
  if [ -n "$min" ]; then
    validate_version "$min"
    # GNU/MSYS sort -V is available on the release hosts; a minimum version
    # above the release version is a client-side reject, so catch it here.
    [ "$(printf '%s\n%s\n' "$min" "$ver" | sort -V | tail -n1)" = "$ver" ] \
      || die "MIVARA_MIN_SUPPORTED ($min) 不能高于发布版本 ($ver)"
  fi

  local json
  json="{\"schema\":1,\"version\":\"${ver}\",\"tag\":\"${tag}\","
  json+="\"pub_date\":\"$(date -u +%Y-%m-%dT%H:%M:%SZ)\","
  [ -z "$min" ] || json+="\"min_supported\":\"${min}\","
  json+="\"page\":\"https://github.com/${REPO_SLUG}/releases/tag/${tag}\","
  if [ -n "${MIVARA_UPDATE_NOTES:-}" ]; then
    local notes
    notes="$(printf '%s' "$MIVARA_UPDATE_NOTES" |
             sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/\r//g' -e 's/\t/ /g' |
             tr '\n' ' ')"
    notes="${notes:0:4000}"
    json+="\"notes\":\"${notes}\","
  fi
  json+="\"platforms\":{${entries}}}"

  printf '%s\n' "$json" > "$tmp"
  "$UPD_SIGN_BIN" sign "$key" "$tmp" "$sig" \
    || { rm -f "$tmp" "$sig"; die "更新清单签名失败"; }
  mv -f "$tmp" "$out"
  "$UPD_SIGN_BIN" verify "$out" "$sig" \
    || die "更新清单自校验失败（私钥与 src/update/update_pubkey.h 不匹配？）"

  if [ -n "${MIVARA_SITE_DIR:-}" ] && [ -d "$MIVARA_SITE_DIR/downloads" ]; then
    cp -f "$out" "$sig" "$MIVARA_SITE_DIR/downloads/"
    ok "已复制 latest.json/.minisig 到 $MIVARA_SITE_DIR/downloads/"
  fi

  ok "dist/latest.json + dist/latest.json.minisig（$ver）"
  printf '    平台: %s\n' "$(printf '%s' "$entries" |
       grep -o '"[a-z0-9_-]*":{' | sed 's/[":{]//g' | tr '\n' ' ')"
  printf '    私钥: %s（离线保存）\n' "$key"
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  manifest_stage "${1:-}"
fi
