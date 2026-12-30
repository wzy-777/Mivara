#!/usr/bin/env bash
# ============================================================================
# Mivara (幻屏) — verify a published release
# ============================================================================
# Checks the published assets against the local dist/ artifacts: the
# releases/latest redirect, the asset list, GitHub's server-computed digests
# and (optionally) a real download of the fixed-name installer.
#
# Usage:
#   bash scripts/release/verify.sh 0.11.5
#   bash scripts/release/verify.sh 0.11.5 --verify-download
#   bash scripts/release/verify.sh 0.11.5 --no-verify-download
#
# This is also the recovery path for an aborted release: it never builds,
# commits or pushes, so it can be rerun after a network failure.
#
# When dist/SHA256SUMS-linux.txt lists the version being verified, every
# Linux asset named there (x86_64 and/or aarch64) and its server digest are
# checked as well.
# ============================================================================

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib.sh"

# ---------------------------------------------------------------------------
# Published-release verification
# ---------------------------------------------------------------------------
# GitHub's release API reports a server-computed `digest` for each asset. That
# checks the published bytes without downloading them, which matters when the
# release CDN is unreachable from this machine (TLS reset / proxy required) even
# though github.com and the API work. The small SHA256SUMS.txt is still fetched
# as a CDN sanity check; the 70 MB installer is re-downloaded only when the
# digests are missing or --verify-download was given.
ASSETS_TSV=""
asset_field() {
  printf '%s\n' "$ASSETS_TSV" \
    | awk -F'\t' -v n="$1" -v f="$2" '$1 == n { print $f; exit }'
}

# Print "<version>\t<tag>" for a signed update manifest, or return non-zero
# when the file is not a valid JSON object with string version/tag fields.
# jq is not a required release-host tool, so a small awk JSON validator reads
# the fields regardless of pretty-printing, whitespace, newlines or key order.
manifest_identity() {
  local f="$1" out ver tag extra raw_bytes clean_bytes
  [ -f "$f" ] || return 1
  # RFC 8259 requires UTF-8 and forbids raw U+0000 bytes. Check them before
  # awk: command substitution below would silently drop NUL bytes (making a
  # corrupt version look valid), and awk locale/byte handling varies.
  raw_bytes="$(LC_ALL=C wc -c < "$f" 2>/dev/null)" || return 1
  clean_bytes="$(LC_ALL=C tr -d '\000' < "$f" 2>/dev/null | LC_ALL=C wc -c)" \
    || return 1
  [ "$raw_bytes" -eq "$clean_bytes" ] || return 1
  if command -v iconv >/dev/null 2>&1; then
    LC_ALL=C iconv -f UTF-8 -t UTF-8 < "$f" >/dev/null 2>&1 || return 1
  fi
  out="$(LC_ALL=C awk '
    BEGIN {
      for (i = 1; i < 32; i++) ctrl[sprintf("%c", i)] = 1
      for (i = 1; i < 256; i++) ord[sprintf("%c", i)] = i
      pos = 1
    }
    { text = text $0 "\n" }
    function fail(msg) {
      exit 1
    }
    function valid_utf8(   i, c, b, need, lo, hi, k, c2) {
      for (i = 1; i <= n; i++) {
        c = substr(text, i, 1)
        b = (c in ord) ? ord[c] : 0
        if (b < 128) continue
        if (b >= 194 && b <= 223) { need = 1; lo = 128; hi = 191 }
        else if (b == 224) { need = 2; lo = 160; hi = 191 }
        else if (b >= 225 && b <= 236) { need = 2; lo = 128; hi = 191 }
        else if (b == 237) { need = 2; lo = 128; hi = 159 }
        else if (b >= 238 && b <= 239) { need = 2; lo = 128; hi = 191 }
        else if (b == 240) { need = 3; lo = 144; hi = 191 }
        else if (b >= 241 && b <= 243) { need = 3; lo = 128; hi = 191 }
        else if (b == 244) { need = 3; lo = 128; hi = 143 }
        else return 0
        if (i + need > n) return 0
        c2 = substr(text, i + 1, 1)
        b = (c2 in ord) ? ord[c2] : 0
        if (b < lo || b > hi) return 0
        for (k = 2; k <= need; k++) {
          c2 = substr(text, i + k, 1)
          b = (c2 in ord) ? ord[c2] : 0
          if (b < 128 || b > 191) return 0
        }
        i += need
      }
      return 1
    }
    function skipws(   c) {
      while (pos <= n) {
        c = substr(text, pos, 1)
        if (c == " " || c == "\t" || c == "\r" || c == "\n") pos++
        else break
      }
    }
    function hexval(h,   k, d, v) {
      v = 0
      for (k = 1; k <= 4; k++) {
        d = index("0123456789abcdef", tolower(substr(h, k, 1))) - 1
        if (d < 0) return -1
        v = v * 16 + d
      }
      return v
    }
    function parse_string(   c, e, cp, lo, out) {
      pos++
      out = ""
      while (pos <= n) {
        c = substr(text, pos, 1)
        if (c == "\"") { pos++; return out }
        if (ctrl[c]) fail("raw control character in string")
        if (c == "\\") {
          pos++
          if (pos > n) fail("dangling escape")
          e = substr(text, pos, 1)
          if (e == "\"" || e == "\\" || e == "/") { out = out e; pos++ }
          else if (e == "b" || e == "f" || e == "n" || e == "r" || e == "t") {
            out = out "?"
            pos++
          } else if (e == "u") {
            if (pos + 4 > n) fail("truncated unicode escape")
            cp = hexval(substr(text, pos + 1, 4))
            if (cp < 0) fail("invalid unicode escape")
            pos += 5
            if (cp >= 55296 && cp <= 56319) {
              if (pos + 5 > n || substr(text, pos, 2) != "\\u")
                fail("unpaired high surrogate")
              lo = hexval(substr(text, pos + 2, 4))
              if (lo < 56320 || lo > 57343) fail("invalid low surrogate")
              pos += 6
              out = out "?"
            } else if (cp >= 56320 && cp <= 57343) {
              fail("unpaired low surrogate")
            } else if (cp >= 32 && cp <= 126) {
              out = out sprintf("%c", cp)
            } else {
              out = out "?"
            }
          } else {
            fail("invalid escape")
          }
          continue
        }
        out = out c
        pos++
      }
      fail("unterminated string")
    }
    function isdigit(c) {
      if (length(c) != 1) return 0
      return index("0123456789", c) > 0
    }
    function parse_literal(lit) {
      if (substr(text, pos, length(lit)) != lit) fail("invalid literal")
      pos += length(lit)
    }
    function parse_number(   c) {
      if (substr(text, pos, 1) == "-") pos++
      c = substr(text, pos, 1)
      if (c == "0") {
        pos++
      } else if (c != "" && index("123456789", c) > 0) {
        pos++
        while (isdigit(substr(text, pos, 1))) pos++
      } else {
        fail("invalid number")
      }
      if (substr(text, pos, 1) == ".") {
        pos++
        if (!isdigit(substr(text, pos, 1))) fail("invalid fraction")
        while (isdigit(substr(text, pos, 1))) pos++
      }
      c = substr(text, pos, 1)
      if (c == "e" || c == "E") {
        pos++
        c = substr(text, pos, 1)
        if (c == "+" || c == "-") pos++
        if (!isdigit(substr(text, pos, 1))) fail("invalid exponent")
        while (isdigit(substr(text, pos, 1))) pos++
      }
    }
    function parse_value(depth,   c) {
      skipws()
      if (pos > n) fail("unexpected end of JSON")
      c = substr(text, pos, 1)
      if (c == "{") { parse_object(depth + 1); return }
      if (c == "[") { parse_array(depth + 1); return }
      if (c == "\"") { parse_string(); return }
      if (c == "t") { parse_literal("true"); return }
      if (c == "f") { parse_literal("false"); return }
      if (c == "n") { parse_literal("null"); return }
      if (c == "-" || isdigit(c)) { parse_number(); return }
      fail("unexpected character")
    }
    function parse_object(depth,   k, c, v) {
      pos++
      skipws()
      if (pos <= n && substr(text, pos, 1) == "}") { pos++; return }
      for (;;) {
        skipws()
        if (pos > n || substr(text, pos, 1) != "\"") fail("expected object key")
        k = parse_string()
        skipws()
        if (pos > n || substr(text, pos, 1) != ":") fail("expected colon")
        pos++
        skipws()
        if (depth == 1 && (k == "version" || k == "tag")) {
          if (k == "version") top_version = ""
          else top_tag = ""
          if (pos <= n && substr(text, pos, 1) == "\"") {
            v = parse_string()
            if (k == "version") top_version = v
            else top_tag = v
          } else {
            parse_value(depth)
          }
        } else {
          parse_value(depth)
        }
        skipws()
        if (pos > n) fail("unclosed object")
        c = substr(text, pos, 1)
        if (c == ",") { pos++; continue }
        if (c == "}") { pos++; return }
        fail("expected comma or closing brace")
      }
    }
    function parse_array(depth,   c) {
      pos++
      skipws()
      if (pos <= n && substr(text, pos, 1) == "]") { pos++; return }
      for (;;) {
        parse_value(depth)
        skipws()
        if (pos > n) fail("unclosed array")
        c = substr(text, pos, 1)
        if (c == ",") { pos++; continue }
        if (c == "]") { pos++; return }
        fail("expected comma or closing bracket")
      }
    }
    END {
      n = length(text)
      if (!valid_utf8()) fail("invalid UTF-8")
      skipws()
      if (pos > n) fail("empty JSON")
      if (substr(text, pos, 1) != "{") fail("top-level JSON value is not an object")
      parse_object(1)
      skipws()
      if (pos <= n) fail("trailing data after JSON")
      if (top_version == "" || top_tag == "") exit 1
      printf "%s\t%s\n", top_version, top_tag
    }
  ' "$f" 2>/dev/null)" || return 1
  case "$out" in
    ''|*$'\n'*|*$'\r'*) return 1 ;;
  esac
  IFS=$'\t' read -r ver tag extra <<< "$out"
  [ -n "$ver" ] && [ -n "$tag" ] && [ -z "$extra" ] || return 1
  case "$ver$tag" in
    *[!A-Za-z0-9._+-]*) return 1 ;;
  esac
  printf '%s\t%s\n' "$ver" "$tag"
}

verify_release() {
  : "${VER:?}" "${TAG:?}" "${HASH:?}"
  step "线上校验"

  LATEST="$(curl_net -sI -o /dev/null -w '%{redirect_url}' "$RELEASE_REPO_URL/releases/latest" 2>/dev/null || true)"
  case "$LATEST" in
    */tag/"$TAG") ok "releases/latest → $TAG" ;;
    *)
      API_LATEST="$(gh_read api "repos/${RELEASE_REPO_SLUG}/releases/latest" --jq .tag_name 2>/dev/null || true)"
      if [ "$API_LATEST" = "$TAG" ]; then
        warn "本机无法读取 releases/latest 的重定向（${LATEST:-无响应}），但 GitHub API 显示 latest=$TAG"
      else
        die "releases/latest 没有指向 $TAG（重定向: ${LATEST:-<无>}，API: ${API_LATEST:-<无>}）—— 更新器会认为没有新版本"
      fi
      ;;
  esac

  ASSETS_TSV="$(gh_read api "repos/${RELEASE_REPO_SLUG}/releases/tags/${TAG}" \
                  --jq '.assets[] | [.name, .size, (.digest // "")] | @tsv')" \
    || die "无法读取 Release $TAG 的资产列表（API 连续超时）"
  ASSETS="$(printf '%s\n' "$ASSETS_TSV" | awk -F'\t' 'NF { printf "%s ", $1 }')"
  for a in "Mivara-Setup-$VER.exe" "Mivara-Setup.exe" "SHA256SUMS.txt"; do
    [ -n "$(asset_field "$a" 1)" ] || die "Release 缺少资产: $a（现有: $ASSETS）"
  done

  # Linux assets are optional for older releases and --no-linux, but when the
  # local SHA256SUMS-linux.txt lists THIS version they are part of this
  # release and must be checked like the Windows ones. (dist/ can still hold
  # the previous release's checksum file, so never trust its mere presence.)
  LINUX_NAMES=()
  LINUX_SUMS_DIGEST=""
  LINUX_SUMS_CURRENT=0
  if [ -f dist/SHA256SUMS-linux.txt ]; then
    if grep -Eq "  Mivara-linux-(x86_64|aarch64)-${VER}\.tar\.gz$" dist/SHA256SUMS-linux.txt; then
      LINUX_SUMS_CURRENT=1
    else
      warn "dist/SHA256SUMS-linux.txt 不是 $VER 的产物，跳过 Linux 校验"
    fi
  fi
  if [ "$LINUX_SUMS_CURRENT" = 1 ]; then
    # Default IFS splits the sha256sum line into hash + name (IFS= would keep
    # the whole line in $lh and leave $ln empty).
    while read -r lh ln; do
      [ -n "${ln:-}" ] || continue
      case "$lh" in
        *[!0-9a-fA-F]*) die "dist/SHA256SUMS-linux.txt 行格式异常: $lh $ln" ;;
      esac
      LINUX_NAMES+=("$ln")
    done < dist/SHA256SUMS-linux.txt
    [ "${#LINUX_NAMES[@]}" -gt 0 ] || die "dist/SHA256SUMS-linux.txt 为空"
    [ -n "$(asset_field SHA256SUMS-linux.txt 1)" ] \
      || die "Release 缺少 Linux 资产: SHA256SUMS-linux.txt（现有: $ASSETS）"
    for a in "${LINUX_NAMES[@]}"; do
      [ -n "$(asset_field "$a" 1)" ] || die "Release 缺少 Linux 资产: $a（现有: $ASSETS）"
    done
    ok "Windows + Linux 资产齐全: $ASSETS"
  else
    ok "三个 Windows 资产齐全: $ASSETS"
  fi

  # Since 1.0.0 the source repository publishes the same release (same asset
  # names). Fail closed when it is missing or incomplete.
  SRC_NAMES="$(gh_read api "repos/${SOURCE_REPO_SLUG}/releases/tags/${TAG}" \
                 --jq '.assets[].name' 2>/dev/null || true)"
  [ -n "$SRC_NAMES" ] || die "源码仓库 ${SOURCE_REPO_SLUG} 缺少 Release $TAG（或 API 不可达）"
  for a in $ASSETS; do
    printf '%s\n' "$SRC_NAMES" | grep -qxF "$a" \
      || die "源码仓库 Release $TAG 缺少资产: $a"
  done
  ok "源码仓库 Release $TAG 资产齐全（与分发仓库一致）"

  # Signed update manifest. Required whenever this release was built with it;
  # older releases and --no-manifest runs simply do not have it. dist/ is not
  # cleaned between versions, so a leftover latest.json from a previous release
  # must not make us expect this version's manifest on GitHub.
  MANIFEST_CURRENT=0
  MANIFEST_DIGEST=""
  SIG_DIGEST=""
  if [ -f dist/latest.json ]; then
    manifest_info=""
    manifest_info="$(manifest_identity dist/latest.json)" \
      || die "dist/latest.json 无法解析（JSON 损坏，或缺少合法的 version/tag 字段）"
    IFS=$'\t' read -r manifest_ver manifest_tag <<< "$manifest_info"
    if [ "$manifest_ver" = "$VER" ] && [ "$manifest_tag" = "$TAG" ]; then
      MANIFEST_CURRENT=1
      [ -f dist/latest.json.minisig ] \
        || die "缺少 dist/latest.json.minisig（dist/latest.json 属于 $VER）"
      for a in latest.json latest.json.minisig; do
        [ -n "$(asset_field "$a" 1)" ] \
          || die "Release 缺少资产: $a（现有: $ASSETS）"
      done
      ok "签名更新清单已上传: latest.json + latest.json.minisig"
    else
      warn "dist/latest.json 属于 ${manifest_ver:-未知} / ${manifest_tag:-未知}，不是 $VER / $TAG，跳过签名更新清单校验"
    fi
  else
    warn "dist/latest.json 不存在，跳过签名更新清单校验"
  fi

  SUMS_LOCAL_HASH="$(sha256sum dist/SHA256SUMS.txt | awk '{print $1}')"
  SUMS_DIGEST="$(asset_field SHA256SUMS.txt 3)"
  DIGEST_OK=1
  for a in "Mivara-Setup-$VER.exe" "Mivara-Setup.exe"; do
    d="$(asset_field "$a" 3)"
    if [ -n "$d" ]; then
      [ "$d" = "sha256:$HASH" ] \
        || die "$a 的服务端摘要不符（$d ≠ sha256:$HASH）"
    else
      DIGEST_OK=0
    fi
  done
  if [ -n "$SUMS_DIGEST" ]; then
    [ "$SUMS_DIGEST" = "sha256:$SUMS_LOCAL_HASH" ] \
      || die "SHA256SUMS.txt 的服务端摘要不符（$SUMS_DIGEST ≠ sha256:$SUMS_LOCAL_HASH）"
  else
    DIGEST_OK=0
  fi

  if [ "${#LINUX_NAMES[@]}" -gt 0 ]; then
    for a in "${LINUX_NAMES[@]}"; do
      case "$a" in SHA256SUMS-linux.txt) continue ;; esac
      want="$(awk -v n="$a" '$2 == n { print $1; exit }' dist/SHA256SUMS-linux.txt)"
      [ -n "$want" ] || die "SHA256SUMS-linux.txt 缺少 $a 的哈希"
      d="$(asset_field "$a" 3)"
      if [ -n "$d" ]; then
        [ "$d" = "sha256:$want" ] \
          || die "$a 的服务端摘要不符（$d ≠ sha256:$want）"
      else
        DIGEST_OK=0
      fi
    done
    LINUX_SUMS_DIGEST="$(asset_field SHA256SUMS-linux.txt 3)"
    if [ -n "$LINUX_SUMS_DIGEST" ]; then
      LINUX_SUMS_HASH="$(sha256sum dist/SHA256SUMS-linux.txt | awk '{print $1}')"
      [ "$LINUX_SUMS_DIGEST" = "sha256:$LINUX_SUMS_HASH" ] \
        || die "SHA256SUMS-linux.txt 的服务端摘要不符（$LINUX_SUMS_DIGEST ≠ sha256:$LINUX_SUMS_HASH）"
    else
      DIGEST_OK=0
    fi
  fi

  # The manifest digests are part of the server-digest gate: --no-verify-download
  # returns early and must not report success when either digest is missing, and
  # a tampered/old manifest must be caught even without downloading it.
  if [ "$MANIFEST_CURRENT" = 1 ]; then
    MANIFEST_DIGEST="$(asset_field latest.json 3)"
    SIG_DIGEST="$(asset_field latest.json.minisig 3)"
    MANIFEST_LOCAL_HASH="$(sha256sum dist/latest.json | awk '{print $1}')"
    SIG_LOCAL_HASH="$(sha256sum dist/latest.json.minisig | awk '{print $1}')"
    if [ -n "$MANIFEST_DIGEST" ]; then
      [ "$MANIFEST_DIGEST" = "sha256:$MANIFEST_LOCAL_HASH" ] \
        || die "latest.json 的服务端摘要不符（$MANIFEST_DIGEST ≠ sha256:$MANIFEST_LOCAL_HASH）"
    else
      DIGEST_OK=0
    fi
    if [ -n "$SIG_DIGEST" ]; then
      [ "$SIG_DIGEST" = "sha256:$SIG_LOCAL_HASH" ] \
        || die "latest.json.minisig 的服务端摘要不符（$SIG_DIGEST ≠ sha256:$SIG_LOCAL_HASH）"
    else
      DIGEST_OK=0
    fi
    if [ -x "$UPD_SIGN_BIN" ]; then
      "$UPD_SIGN_BIN" verify dist/latest.json dist/latest.json.minisig >/dev/null \
        || die "本地 latest.json 的签名校验失败"
    fi
  fi

  if [ "$DIGEST_OK" = 1 ]; then
    if [ "${#LINUX_NAMES[@]}" -gt 0 ]; then
      ok "GitHub 服务端摘要与本地构建一致（Windows + Linux 资产）"
    else
      ok "GitHub 服务端摘要与本地构建一致（Windows 资产）"
    fi
  else
    warn "GitHub 未返回完整的资产摘要，线上字节只能靠下载复验"
  fi

  case "$VERIFY_DOWNLOAD" in
    none)
      if [ "$DIGEST_OK" = 1 ]; then
        warn "已跳过全部下载复验（--no-verify-download）；服务端摘要已校验"
        return 0
      fi
      die "--no-verify-download 且 GitHub 未返回资产摘要：无法验证线上字节"
      ;;
    full) FULL_DL=1 ;;
    *)    if [ "$DIGEST_OK" = 1 ]; then FULL_DL=0; else FULL_DL=1; fi ;;
  esac

  TMP="$(mktemp -d)"
  trap 'rm -rf "$TMP"' EXIT

  # The small checksum file is cheap and proves the release CDN serves this
  # release; do it even when the digests already matched.
  if curl_net -fsSL -o "$TMP/SHA256SUMS.txt" \
       "$RELEASE_REPO_URL/releases/download/$TAG/SHA256SUMS.txt"; then
    diff -q "$TMP/SHA256SUMS.txt" dist/SHA256SUMS.txt >/dev/null \
      || die "已发布的 SHA256SUMS.txt 与本地不一致"
    ok "已发布的 SHA256SUMS.txt 与本地一致"
  elif [ -n "$SUMS_DIGEST" ]; then
    warn "本机无法直接下载 SHA256SUMS.txt；服务端摘要已校验，下载复验跳过"
  else
    die "下载已发布的 SHA256SUMS.txt 失败，且服务端没有摘要可校验"
  fi

  if [ "${#LINUX_NAMES[@]}" -gt 0 ]; then
    if curl_net -fsSL -o "$TMP/SHA256SUMS-linux.txt" \
         "$RELEASE_REPO_URL/releases/download/$TAG/SHA256SUMS-linux.txt"; then
      diff -q "$TMP/SHA256SUMS-linux.txt" dist/SHA256SUMS-linux.txt >/dev/null \
        || die "已发布的 SHA256SUMS-linux.txt 与本地不一致"
      ok "已发布的 SHA256SUMS-linux.txt 与本地一致"
    elif [ -n "$LINUX_SUMS_DIGEST" ]; then
      warn "本机无法直接下载 SHA256SUMS-linux.txt；服务端摘要已校验，下载复验跳过"
    else
      die "下载已发布的 SHA256SUMS-linux.txt 失败，且服务端没有摘要可校验"
    fi
  fi

  if [ "$MANIFEST_CURRENT" = 1 ]; then
    if curl_net -fsSL -o "$TMP/latest.json" \
         "$RELEASE_REPO_URL/releases/download/$TAG/latest.json" &&
       curl_net -fsSL -o "$TMP/latest.json.minisig" \
         "$RELEASE_REPO_URL/releases/download/$TAG/latest.json.minisig"; then
      diff -q "$TMP/latest.json" dist/latest.json >/dev/null \
        || die "已发布的 latest.json 与本地不一致"
      diff -q "$TMP/latest.json.minisig" dist/latest.json.minisig >/dev/null \
        || die "已发布的 latest.json.minisig 与本地不一致"
      if [ -x "$UPD_SIGN_BIN" ]; then
        "$UPD_SIGN_BIN" verify "$TMP/latest.json" "$TMP/latest.json.minisig" \
          || die "线上 latest.json 的签名校验失败"
        ok "线上 latest.json 签名与本地一致"
      else
        ok "线上 latest.json/.minisig 与本地一致（本地未构建签名工具，跳过独立验签）"
      fi
    elif [ -n "$MANIFEST_DIGEST" ] && [ -n "$SIG_DIGEST" ]; then
      warn "本机无法直接下载更新清单；服务端摘要已校验"
    else
      die "下载已发布的 latest.json/.minisig 失败，且服务端没有摘要可校验"
    fi
  fi

  if [ "$FULL_DL" = 0 ]; then
    ok "服务端摘要已覆盖资产字节，跳过下载（--verify-download 可强制复验）"
    return 0
  fi

  if curl_net -fsSL -o "$TMP/Mivara-Setup.exe" \
       "$RELEASE_REPO_URL/releases/latest/download/Mivara-Setup.exe"; then
    DL_HASH="$(sha256sum "$TMP/Mivara-Setup.exe" | awk '{print $1}')"
    [ "$DL_HASH" = "$HASH" ] \
      || die "下载回来的安装包哈希不符（线上 $DL_HASH ≠ 本地 $HASH）"
    ok "固定名直链下载的安装包哈希与本地一致 —— 应用内更新会校验通过"
  elif [ -n "$(asset_field Mivara-Setup.exe 3)" ]; then
    warn "本机无法直接下载固定名安装包；服务端摘要已校验，下载复验跳过"
  else
    die "从固定名永久直链下载失败，且服务端没有摘要可校验"
  fi

  if curl_net -fsSL -o "$TMP/Mivara-Setup-$VER.exe" \
       "$RELEASE_REPO_URL/releases/download/$TAG/Mivara-Setup-$VER.exe"; then
    DL_HASH="$(sha256sum "$TMP/Mivara-Setup-$VER.exe" | awk '{print $1}')"
    [ "$DL_HASH" = "$HASH" ] \
      || die "下载回来的 Mivara-Setup-$VER.exe 哈希不符（线上 $DL_HASH ≠ 本地 $HASH）"
    ok "版本名安装包下载复验通过"
  elif [ -n "$(asset_field "Mivara-Setup-$VER.exe" 3)" ]; then
    warn "本机无法直接下载版本名安装包；服务端摘要已校验，下载复验跳过"
  else
    die "下载 Mivara-Setup-$VER.exe 失败，且服务端没有摘要可校验"
  fi

  # Linux assets are small compared with the Windows installer; --verify-download
  # re-fetches every one of them.
  local n want got
  for n in "${LINUX_NAMES[@]}"; do
    case "$n" in SHA256SUMS-linux.txt) continue ;; esac
    want="$(awk -v x="$n" '$2 == x { print $1; exit }' dist/SHA256SUMS-linux.txt)"
    if curl_net -fsSL -o "$TMP/$n" "$RELEASE_REPO_URL/releases/download/$TAG/$n"; then
      got="$(sha256sum "$TMP/$n" | awk '{print $1}')"
      [ "$got" = "$want" ] \
        || die "下载回来的 $n 哈希不符（线上 $got ≠ 本地 $want）"
      ok "$n 下载复验通过"
    elif [ -n "$(asset_field "$n" 3)" ]; then
      warn "本机无法直接下载 $n；服务端摘要已校验，下载复验跳过"
    else
      die "下载 $n 失败，且服务端没有摘要可校验"
    fi
  done
}

main_verify() {
  local ver="" want="auto"
  while [ $# -gt 0 ]; do
    case "$1" in
      -h|--help)            usage_from_header "$0" 18; exit 0 ;;
      --verify-download)    want=full ;;
      --no-verify-download) want=none ;;
      -*)                   die "unknown option: $1 (see --help)" ;;
      *)                    [ -z "$ver" ] || die "多余参数: $1"; ver="$1" ;;
    esac
    shift
  done
  require_repo
  ver="${ver:-$(read_version)}"
  validate_version "$ver"
  VER="$ver"
  TAG="v${VER}"
  VERIFY_DOWNLOAD="$want"

  [ -f "dist/Mivara-Setup-$VER.exe" ] \
    || die "需要本地安装包: dist/Mivara-Setup-$VER.exe"
  [ -f dist/SHA256SUMS.txt ] || die "需要 dist/SHA256SUMS.txt"
  HASH="$(sha256sum "dist/Mivara-Setup-$VER.exe" | awk '{print $1}')"

  init_gh_auth
  gh_auth_ok || die "gh 未登录或 API 不可达（gh auth login，或设置 GH_TOKEN）"
  timeout_cmd 60 git ls-remote --tags "$REMOTE" "refs/tags/$TAG" | grep -q . \
    || die "远端没有 tag $TAG —— 这不是一个已发布的版本"
  ok "tag $TAG 已推送"

  verify_release
  step "校验完成（未构建、未提交、未推送）"
  printf '  Release : %s/releases/tag/%s\n' "$RELEASE_REPO_URL" "$TAG"
  printf '  SHA-256 : %s\n' "$HASH"
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  main_verify "$@"
fi
