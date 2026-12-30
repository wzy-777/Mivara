#!/usr/bin/env bash
# ============================================================================
# Mivara (幻屏) — shared release tooling
# ============================================================================
# Sourced by release.sh (repo root) and by the standalone scripts in this
# directory (build.sh / package.sh / bump.sh / winget.sh / verify.sh).
#
# Keep this file free of side effects that need the network or GitHub: it may
# be sourced by a local packaging run that has no gh login and no network.
# Network-dependent setup lives in init_gh_auth() and is called explicitly.
# ============================================================================

set -euo pipefail

RELEASE_SCRIPTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="${ROOT:-$(cd "$RELEASE_SCRIPTS_DIR/../.." && pwd)}"

# ---------------------------------------------------------------------------
# Configuration (override via environment)
# ---------------------------------------------------------------------------
# Source repository: private/working tree, CI runs and git tags.
SOURCE_REPO_SLUG="${SOURCE_REPO_SLUG:-wzy-777/Mivara}"
# Public distribution repositories: releases, assets and signed manifests.
# Keep these public; clients download from them anonymously.
RELEASE_REPO_SLUG="${RELEASE_REPO_SLUG:-wzy-777/Mivara-Releases}"
RELEASE_GITEE_OWNER="${RELEASE_GITEE_OWNER:-Zhiyuan_WZY}"
RELEASE_GITEE_REPO="${RELEASE_GITEE_REPO:-Mivara-Releases}"
SOURCE_REPO_URL="https://github.com/${SOURCE_REPO_SLUG}"
RELEASE_REPO_URL="https://github.com/${RELEASE_REPO_SLUG}"
RELEASE_GITEE_URL="https://gitee.com/${RELEASE_GITEE_OWNER}/${RELEASE_GITEE_REPO}"
GITEE_API_ROOT="${GITEE_API_ROOT:-https://gitee.com/api/v5}"
REMOTE="${REMOTE:-origin}"
BRANCH="${BRANCH:-main}"
PROXY="${PROXY:-}"   # optional; only tried after a direct attempt fails
PORTABLE_FLAGS="${PORTABLE_FLAGS:--O3 -march=x86-64 -flto}" # release/installer builds MUST use portable flags (the makefile default)
MSYS_BASH="${MSYS_BASH:-C:/msys64/usr/bin/bash.exe}"

# ---------------------------------------------------------------------------
# Terminal helpers
# ---------------------------------------------------------------------------
step() { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
ok()   { printf '    \033[32mok\033[0m  %s\n' "$*"; }
warn() { printf '    \033[33m!\033[0m   %s\n' "$*" >&2; }
die()  { printf '\n\033[31mERROR:\033[0m %s\n' "$*" >&2; exit 1; }

# GNU timeout is present in Git Bash and Linux, but not in stock macOS.
timeout_cmd() {
  local d="$1"; shift
  if command -v timeout >/dev/null 2>&1; then timeout "$d" "$@"; else "$@"; fi
}

# Print the leading comment block of a script as help text. Stops at the first
# non-comment line, so a header can grow without updating a line range.
usage_from_header() {
  awk 'NR == 1 { next }
       /^#/ { sub(/^# ?/, ""); print; next }
       { exit }' "${1:-$0}"
}

require_repo() {
  cd "$ROOT"
  [ -f makefile ] && [ -d src ] || die "看起来不是 Mivara 仓库根目录: $ROOT"
}

# Maintainer-only Ed25519 signing tool (never shipped). On Windows make is
# only reachable through MSYS2 bash; on POSIX the host make is fine.
SIGN_TOOL_EXE=""
case "$(uname -s 2>/dev/null)" in
  MINGW*|MSYS*|CYGWIN*) SIGN_TOOL_EXE=".exe" ;;
esac
UPD_SIGN_BIN="$ROOT/bin/upd_sign$SIGN_TOOL_EXE"

build_sign_tool() {
  step "构建签名工具"
  if [ -n "$SIGN_TOOL_EXE" ]; then
    "$MSYS_BASH" -lc "export PATH=/mingw64/bin:/usr/bin:\$PATH; export OS=Windows_NT; cd \"$ROOT\"; make sign-tool" \
      || die "构建 bin/upd_sign$SIGN_TOOL_EXE 失败"
  else
    ( cd "$ROOT" && make sign-tool ) || die "构建 bin/upd_sign 失败"
  fi
  [ -x "$UPD_SIGN_BIN" ] || die "签名工具缺失: $UPD_SIGN_BIN"
}

# ---------------------------------------------------------------------------
# Version helpers (single source: src/version.h)
# ---------------------------------------------------------------------------
read_version() {
  local v
  v="$(sed -n 's/^#define[[:space:]]\+MIVARA_VERSION[[:space:]]\+"\([^"]*\)".*/\1/p' "$ROOT/src/version.h")"
  [ -n "$v" ] || die "src/version.h 里找不到 MIVARA_VERSION"
  printf '%s' "$v"
}

validate_version() {
  case "$1" in
    ''|*[!0-9.]*) die "版本号必须是 X.Y.Z 形式（不带 v）: $1" ;;
  esac
  printf '%s' "$1" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+$' \
    || die "版本号必须是 X.Y.Z 形式（不带 v）: $1"
}

# ---------------------------------------------------------------------------
# Tool detection (ISCC / gh)
# ---------------------------------------------------------------------------
ISCC_BIN="${ISCC_BIN:-}"

detect_iscc() {
  if [ -n "$ISCC_BIN" ]; then printf '%s' "$ISCC_BIN"; return; fi
  if [ -n "${ISCC:-}" ]; then printf '%s' "$ISCC"; return; fi
  if command -v iscc >/dev/null 2>&1; then command -v iscc; return; fi
  # Inno Setup 6/7, machine-wide (any drive) or per-user. Winget installed it
  # per-user on this machine, and Program Files is not always on C:.
  for base in "/c/Program Files" "/c/Program Files (x86)" \
              "/d/Program Files" "/d/Program Files (x86)" \
              "/e/Program Files" "/e/Program Files (x86)"; do
    for v in 7 6; do
      p="$base/Inno Setup $v/ISCC.exe"
      if [ -x "$p" ]; then printf '%s' "$p"; return; fi
    done
  done
  if [ -n "${LOCALAPPDATA:-}" ]; then
    local appdata
    appdata="$(cygpath -u "$LOCALAPPDATA" 2>/dev/null || printf '%s' "$LOCALAPPDATA")"
    for v in 7 6; do
      p="$appdata/Programs/Inno Setup $v/ISCC.exe"
      if [ -x "$p" ]; then printf '%s' "$p"; return; fi
    done
  fi
  printf ''
}

iscc_bin() {
  ISCC_BIN="$(detect_iscc)"
  printf '%s' "$ISCC_BIN"
}

GH_BIN="${GH_BIN:-}"

detect_gh() {
  if [ -n "$GH_BIN" ] && [ -x "$GH_BIN" ]; then printf '%s' "$GH_BIN"; return; fi
  if [ -n "${GH:-}" ] && [ -x "${GH}" ]; then printf '%s' "$GH"; return; fi
  # `command -v gh` reports this file's own gh() wrapper name once it has been
  # defined, which then executes as an empty/recursive command. type -P
  # bypasses functions and aliases and yields the real executable path.
  local g
  g="$(type -P gh 2>/dev/null || true)"
  if [ -n "$g" ] && [ -x "$g" ]; then printf '%s' "$g"; return; fi
  for p in "/c/Program Files/GitHub CLI/gh.exe" "/c/Program Files (x86)/GitHub CLI/gh.exe" \
           "/usr/bin/gh" "/usr/local/bin/gh" "/opt/homebrew/bin/gh"; do
    if [ -x "$p" ]; then printf '%s' "$p"; return; fi
  done
  # winget installs to a versioned package directory and only adds a shim to
  # the Windows PATH; Git Bash started before the install does not see it.
  if [ -n "${LOCALAPPDATA:-}" ]; then
    local appdata
    appdata="$(cygpath -u "$LOCALAPPDATA" 2>/dev/null || printf '%s' "$LOCALAPPDATA")"
    for p in "$appdata"/Microsoft/WinGet/Links/gh.exe \
             "$appdata"/Microsoft/WinGet/Packages/GitHub.cli_*/bin/gh.exe \
             "$appdata"/Programs/GitHub\ CLI/gh.exe; do
      if [ -x "$p" ]; then printf '%s' "$p"; return; fi
    done
  fi
  printf ''
}

gh_bin() {
  GH_BIN="$(detect_gh)"
  [ -n "$GH_BIN" ] || die "找不到 gh CLI（设置 GH=/path/to/gh.exe）"
  printf '%s' "$GH_BIN"
}

gh() { "$(gh_bin)" "$@"; }

# Gitee publishing uses a self-contained Python 3 script (stdlib only).
PYTHON_BIN="${PYTHON_BIN:-}"
detect_python() {
  if [ -n "$PYTHON_BIN" ] && [ -x "$PYTHON_BIN" ]; then printf '%s' "$PYTHON_BIN"; return; fi
  local p
  for p in python3 python; do
    if command -v "$p" >/dev/null 2>&1; then command -v "$p"; return; fi
  done
  printf ''
}
python_bin() {
  PYTHON_BIN="$(detect_python)"
  [ -n "$PYTHON_BIN" ] || die "找不到 Python 3（Gitee 发布脚本需要；设置 PYTHON_BIN=...）"
  printf '%s' "$PYTHON_BIN"
}

# Read-only GitHub calls retry with backoff. This network intermittently drops
# api.github.com's TLS handshake; a single timeout must not look like a missing
# release or an invalid token.
gh_read() {
  local n=0 delay=2 max=4
  # With a proxy configured, give the direct route fewer attempts so the
  # fallback is reachable without burning four 60 s timeouts first.
  [ -n "$PROXY" ] && max=2
  until timeout_cmd 60 "$(gh_bin)" "$@"; do
    n=$((n + 1))
    [ "$n" -ge "$max" ] && break
    sleep "$delay"
    delay=$((delay * 2))
  done
  if [ "$n" -lt "$max" ]; then return 0; fi
  [ -n "$PROXY" ] || return 1
  warn "gh 直连失败，改用代理 $PROXY 重试"
  n=0
  delay=2
  until HTTPS_PROXY="$PROXY" HTTP_PROXY="$PROXY" \
        timeout_cmd 60 "$(gh_bin)" "$@"; do
    n=$((n + 1))
    [ "$n" -ge 2 ] && return 1
    sleep "$delay"
    delay=$((delay * 2))
  done
  return 0
}
gh_auth_ok() { gh_read auth status >/dev/null 2>&1; }

# If gh has no stored login, reuse the token Git Credential Manager already
# holds for github.com. This is what release runs have used manually; doing it
# here means `./release.sh` works in a fresh shell without exporting GH_TOKEN.
# Only consult GCM when gh itself is not authenticated, so a normal gh login is
# never overridden. Network + gh required — call this explicitly, never at
# source time (a local packaging run must not touch the network).
init_gh_auth() {
  # gh_bin renders the path through command substitution, so its GH_BIN side
  # effect stays in that subshell; capture it here or the check below always
  # sees an empty value and skips the GCM fallback entirely.
  GH_BIN="$(gh_bin)"
  if [ -z "${GH_TOKEN:-}" ] && [ -z "${GITHUB_TOKEN:-}" ]; then
    local gh_auth=0
    if timeout_cmd 30 "$GH_BIN" auth status >/dev/null 2>&1; then
      gh_auth=1
    elif [ -n "$PROXY" ] && HTTPS_PROXY="$PROXY" HTTP_PROXY="$PROXY" \
         timeout_cmd 30 "$GH_BIN" auth status >/dev/null 2>&1; then
      gh_auth=1
    fi
    if [ "$gh_auth" = 0 ]; then
      # GCM can return an expired stored OAuth token; a git network call gives
      # it the 401 it needs to refresh, and the next fill returns the new value.
      timeout_cmd 60 git ls-remote --heads "$REMOTE" >/dev/null 2>&1 \
        || { [ -n "$PROXY" ] && timeout_cmd 60 git -c "http.proxy=$PROXY" \
               ls-remote --heads "$REMOTE" >/dev/null 2>&1; } \
        || true
      local gcm_token=""
      gcm_token="$(printf 'protocol=https\nhost=github.com\n\n' | git credential fill 2>/dev/null \
                     | sed -n 's/^password=//p' || true)"
      if [ -n "$gcm_token" ]; then
        export GH_TOKEN="$gcm_token"
        # curl reaches api.github.com more reliably than gh here; a failed check
        # is not proof the token is bad (it is usually a TLS timeout), so keep it
        # and let the retrying callers report a real auth error.
        # Pass the Authorization header through curl's config stdin: putting the
        # token in -H would expose it in this process's argv (/proc/<pid>/cmdline).
        local auth_cfg probe_ok=0
        auth_cfg="$(printf 'header = "Authorization: Bearer %s"\n' \
                      "$(printf '%s' "$gcm_token" | sed 's/[\\"]/\\&/g')")"
        if printf '%s\n' "$auth_cfg" | curl -fsS -m 15 --config - \
             -H "User-Agent: Mivara-release" https://api.github.com/user >/dev/null 2>&1; then
          probe_ok=1
        elif [ -n "$PROXY" ] && printf '%s\n' "$auth_cfg" | \
             curl -fsS -m 15 -x "$PROXY" --config - \
               -H "User-Agent: Mivara-release" https://api.github.com/user >/dev/null 2>&1; then
          probe_ok=1
        fi
        if [ "$probe_ok" = 1 ]; then
          ok "使用 Git Credential Manager 中的 GitHub 凭据"
        else
          warn "Git Credential Manager 凭据暂时无法验证（网络超时）；仍将尝试使用"
        fi
      fi
    fi
  fi
}

# ---------------------------------------------------------------------------
# Network helpers
# ---------------------------------------------------------------------------
git_net() {
  if git "$@"; then return 0; fi
  [ -n "$PROXY" ] || return 1
  warn "直接连接失败，改用代理 $PROXY 重试"
  git -c "http.proxy=$PROXY" "$@"
}

gh_net() {
  if gh "$@"; then return 0; fi
  [ -n "$PROXY" ] || return 1
  warn "直接连接失败，改用代理 $PROXY 重试"
  HTTPS_PROXY="$PROXY" HTTP_PROXY="$PROXY" gh "$@"
}

# Optional proxy fallback: only used when the direct attempt fails.
# A verification step must not report a false failure after a good release.
curl_net() {
  local n=0 errf
  # Never let a dead CDN hang the release: give up connecting quickly, and
  # abort a stalled body after 60 s below 4 KB/s. Slow-but-alive transfers
  # still finish. curl's per-attempt stderr is held back and only printed if
  # every attempt fails, so a successful retry does not spray errors.
  local opts=(--connect-timeout 10 --speed-limit 4096 --speed-time 60)
  errf="$(mktemp)"
  if curl "${opts[@]}" "$@" 2>"$errf"; then rm -f "$errf"; return 0; fi
  if [ -n "$PROXY" ]; then
    warn "curl 直连失败，改用代理 $PROXY 重试"
    if curl -x "$PROXY" "${opts[@]}" "$@" 2>"$errf"; then rm -f "$errf"; return 0; fi
  fi
  # Direct connections to the release CDN are reset intermittently; retry a
  # couple of times before treating the download as unavailable.
  while [ "$n" -lt 2 ]; do
    n=$((n + 1))
    sleep 2
    if curl "${opts[@]}" "$@" 2>"$errf"; then rm -f "$errf"; return 0; fi
  done
  cat "$errf" >&2
  rm -f "$errf"
  return 1
}
