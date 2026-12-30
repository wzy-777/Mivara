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
#   MIVARA_UPDATE_NOTES     optional short notes string (<=4096 bytes decoded)
#   MIVARA_SITE_DIR         optional mivara.link checkout; copies into downloads/
#
# The manifest lists the public distribution repository URL and the mivara.link
# mirror for every asset. Both are inside the signed file; the client may try
# either (and its Gitee attachment fallback) and must still match the signed
# SHA-256/size.
# ============================================================================
set -euo pipefail

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib.sh"

# Escape notes for the JSON string while enforcing the client parser limits:
# decoded notes <= 4096 bytes (kMaxNotes) and escaped content <= 8192 bytes.
# Truncation happens before escaping on a UTF-8 character boundary, and every
# 0x01-0x1F control byte is escaped as \uXXXX (CR is dropped and tab/LF become
# spaces, matching the previous filtering), so truncation can never split an
# escape pair. Sets ESCAPED_NOTES, NOTES_RAW_BYTES, NOTES_ESC_BYTES and
# NOTES_TRUNCATED.
escape_manifest_notes() {
  local s="$1"
  local LC_ALL=C
  s="${s//$'\r'/}"
  local out="" i=0 n=${#s} raw=0 esc=0 truncated=0
  local c b c2 b2 esc_unit raw_inc esc_inc unit_len ok j hex
  while [ "$i" -lt "$n" ]; do
    c="${s:i:1}"
    printf -v b '%d' "'$c"
    unit_len=1
    raw_inc=1
    esc_inc=1
    if [ "$b" -lt 32 ]; then
      if [ "$b" -eq 9 ] || [ "$b" -eq 10 ]; then
        esc_unit=" "
      else
        printf -v hex '%04x' "$b"
        esc_unit="\\u${hex}"
        esc_inc=6
      fi
    elif [ "$b" -eq 34 ]; then
      esc_unit='\"'
      esc_inc=2
    elif [ "$b" -eq 92 ]; then
      esc_unit='\\'
      esc_inc=2
    elif [ "$b" -ge 194 ] && [ "$b" -le 244 ]; then
      if [ "$b" -le 223 ]; then
        unit_len=2
      elif [ "$b" -le 239 ]; then
        unit_len=3
      else
        unit_len=4
      fi
      ok=1
      if [ $((i + unit_len)) -le "$n" ]; then
        j=1
        while [ "$j" -lt "$unit_len" ]; do
          c2="${s:i+j:1}"
          printf -v b2 '%d' "'$c2"
          if [ "$b2" -lt 128 ] || [ "$b2" -gt 191 ]; then
            ok=0
            break
          fi
          j=$((j + 1))
        done
      else
        ok=0
      fi
      if [ "$ok" = 1 ]; then
        esc_unit="${s:i:unit_len}"
        raw_inc="$unit_len"
        esc_inc="$unit_len"
      else
        unit_len=1
        esc_unit="$c"
      fi
    else
      esc_unit="$c"
    fi
    if [ $((raw + raw_inc)) -gt 4096 ] || [ $((esc + esc_inc)) -gt 8192 ]; then
      truncated=1
      break
    fi
    out+="$esc_unit"
    raw=$((raw + raw_inc))
    esc=$((esc + esc_inc))
    i=$((i + unit_len))
  done
  ESCAPED_NOTES="$out"
  NOTES_RAW_BYTES="$raw"
  NOTES_ESC_BYTES="$esc"
  NOTES_TRUNCATED="$truncated"
}

# Release-side mirror of the client's strict manifest string rules: 64 KiB JSON
# cap, no raw control bytes, valid escape pairs, every string <= 8192 decoded /
# escaped bytes and notes <= 4096 decoded bytes. Catches a broken notes escape
# before signing or uploading it.
manifest_selfcheck() {
  local f="$1" size
  size="$(stat -c %s "$f" 2>/dev/null || wc -c < "$f")"
  size="$(printf '%s' "$size" | tr -d '[:space:]')"
  if [ -z "$size" ] || [ "$size" -le 0 ] || [ "$size" -gt 65536 ]; then
    warn "清单大小异常（${size:-未知} 字节），超过客户端 64 KiB 上限"
    return 1
  fi
  if command -v jq >/dev/null 2>&1; then
    jq -e . "$f" >/dev/null 2>&1 || { warn "清单不是合法 JSON（jq 自检失败）"; return 1; }
  fi
  LC_ALL=C awk '
    function fail(msg) {
      printf "manifest self-check: %s\n", msg > "/dev/stderr"
      failed = 1
      exit 1
    }
    function hexval(h, k, d, v) {
      v = 0
      for (k = 1; k <= 4; k++) {
        d = index("0123456789abcdef", tolower(substr(h, k, 1))) - 1
        if (d < 0) return -1
        v = v * 16 + d
      }
      return v
    }
    BEGIN {
      for (i = 1; i < 256; i++) code[sprintf("%c", i)] = i
      text = ""
    }
    {
      text = text $0 "\n"
    }
    END {
      if (failed) exit 1
      if (substr(text, length(text), 1) != "\n") fail("missing trailing newline")
      text = substr(text, 1, length(text) - 1)
      n = length(text)
      if (n == 0) fail("empty manifest")
      if (n > 65536) fail("manifest exceeds 64 KiB")
      instr = 0
      depth = 0
      i = 1
      while (i <= n) {
        c = substr(text, i, 1)
        b = code[c] + 0
        if (!instr) {
          if (b < 32) fail("raw control byte outside string")
          if (c == "\"") {
            instr = 1
            strdec = 0
            straesc = 0
            start = i + 1
            i++
            continue
          }
          if (c == "{" || c == "[") { depth++; i++; continue }
          if (c == "}" || c == "]") {
            depth--
            if (depth < 0) fail("unbalanced brackets")
            i++
            continue
          }
          i++
          continue
        }
        if (b < 32) fail("raw control byte in JSON string")
        if (c == "\"") {
          instr = 0
          content = substr(text, start, i - start)
          j = i + 1
          while (j <= n) {
            c2 = substr(text, j, 1)
            if (c2 == " " || c2 == "\t" || c2 == "\r" || c2 == "\n") { j++; continue }
            break
          }
          iskey = (j <= n && substr(text, j, 1) == ":")
          if (iskey) {
            curkey[depth] = content
          } else {
            if (strdec > 8192) fail("string exceeds 8192 decoded bytes")
            if (straesc > 8192) fail("string exceeds 8192 escaped bytes")
            if (depth == 1 && curkey[depth] == "notes") {
              if (strdec > 4096) fail("notes exceeds 4096 decoded bytes")
              if (straesc > 8192) fail("notes exceeds 8192 escaped bytes")
              curkey[depth] = ""
            }
          }
          i++
          continue
        }
        if (c == "\\") {
          if (i + 1 > n) fail("dangling backslash")
          e = substr(text, i + 1, 1)
          if (index("\"\\/bfnrt", e) > 0) {
            strdec += 1
            straesc += 2
            i += 2
            continue
          }
          if (e != "u") fail("invalid escape sequence")
          if (i + 5 > n) fail("truncated \\u escape")
          hex = substr(text, i + 2, 4)
          cp = hexval(hex)
          if (cp < 0) fail("invalid \\u escape")
          consume = 6
          if (cp >= 55296 && cp <= 56319) {
            if (i + 11 > n || substr(text, i + 6, 2) != "\\u") fail("unpaired high surrogate")
            lo = hexval(substr(text, i + 8, 4))
            if (lo < 56320 || lo > 57343) fail("invalid low surrogate")
            cp = 65536 + (cp - 55296) * 1024 + (lo - 56320)
            consume = 12
          } else if (cp >= 56320 && cp <= 57343) {
            fail("unpaired low surrogate")
          }
          if (cp <= 127) nb = 1
          else if (cp <= 2047) nb = 2
          else if (cp <= 65535) nb = 3
          else nb = 4
          strdec += nb
          straesc += consume
          i += consume
          continue
        }
        strdec += 1
        straesc += 1
        i++
      }
      if (instr) fail("unterminated string")
      if (depth != 0) fail("unbalanced brackets")
      exit 0
    }
  ' "$f"
}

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
    entries+="${sep}\"${key}\":{\"urls\":[\"${RELEASE_REPO_URL}/releases/download/${tag}/${name}\",\"https://mivara.link/downloads/${name}\"],\"sha256\":\"${hash}\",\"size\":${size}}"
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
  json+="\"page\":\"${RELEASE_REPO_URL}/releases/tag/${tag}\","
  if [ -n "${MIVARA_UPDATE_NOTES:-}" ]; then
    escape_manifest_notes "$MIVARA_UPDATE_NOTES"
    if [ "$NOTES_TRUNCATED" = 1 ]; then
      warn "MIVARA_UPDATE_NOTES 超出客户端上限，已按 UTF-8 字符边界截断（解码 ${NOTES_RAW_BYTES} 字节，转义 ${NOTES_ESC_BYTES} 字节）"
    fi
    json+="\"notes\":\"${ESCAPED_NOTES}\","
  fi
  json+="\"platforms\":{${entries}}}"

  printf '%s\n' "$json" > "$tmp"
  manifest_selfcheck "$tmp" \
    || { rm -f "$tmp"; die "更新清单自检失败（客户端解析器会拒绝该清单）"; }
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
