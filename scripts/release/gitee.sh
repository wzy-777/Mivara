#!/usr/bin/env bash
# ============================================================================
# Mivara (幻屏) — publish / verify the Gitee distribution mirror
# ============================================================================
# Mirrors an already-published release's assets, signed latest.json/.minisig
# and a per-tag attachment locator map to the public Gitee distribution
# repository (default Zhiyuan_WZY/Mivara-Releases). The repository is created
# automatically as a public repository when missing.
#
# Usage:
#   GITEE_TOKEN=... bash scripts/release/gitee.sh 0.15.2
#   bash scripts/release/gitee.sh 0.15.2 --verify-only
#   bash scripts/release/gitee.sh 0.15.2 --verify-only --verify-download
#
# Environment:
#   GITEE_TOKEN            Gitee personal access token (projects scope; publish only)
#   RELEASE_GITEE_OWNER    default Zhiyuan_WZY
#   RELEASE_GITEE_REPO     default Mivara-Releases
#   GITEE_API_ROOT         default https://gitee.com/api/v5
#
# The script requires the release files in dist/ (Mivara-Setup*.exe,
# SHA256SUMS.txt, optional Linux packages, latest.json + latest.json.minisig).
# release.sh calls gitee_publish_stage automatically after creating the GitHub
# release; use this standalone entry to repair or re-verify the Gitee mirror.
# ============================================================================

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib.sh"

GITEE_DIST="${DIST:-$ROOT/dist}"

gitee_require_token() {
  [ -n "${GITEE_TOKEN:-}" ] || die "缺少 GITEE_TOKEN（Gitee 私人令牌，projects 权限；不需要 Gitee 时用 --no-gitee）"
}

gitee_publish_stage() {
  local ver="$1" tag="${2:-v$1}" notes="${3:-}"
  validate_version "$ver"
  [ -n "$notes" ] && [ -f "$notes" ] || die "缺少发行说明: ${notes:-<未提供>}"
  gitee_require_token
  local py args=()
  py="$(python_bin)"
  args=(--tag "$tag" --assets "$GITEE_DIST" --body "$notes")
  if [ -f "$RELEASE_SCRIPTS_DIR/release-repo-readme.md" ]; then
    args+=(--readme "$RELEASE_SCRIPTS_DIR/release-repo-readme.md")
  fi
  step "同步到 Gitee 发布仓库（$RELEASE_GITEE_OWNER/$RELEASE_GITEE_REPO · $tag）"
  "$py" "$RELEASE_SCRIPTS_DIR/gitee_publish.py" "${args[@]}" || return $?
  ok "Gitee 发布完成: $RELEASE_GITEE_URL/releases"
}

gitee_verify_stage() {
  local ver="$1" extra="${2:-}"
  validate_version "$ver"
  local py args=("$RELEASE_SCRIPTS_DIR/gitee_publish.py" --tag "v$ver" --assets "$GITEE_DIST" --verify-only)
  py="$(python_bin)"
  [ "$extra" = "--verify-download" ] && args+=(--verify-download)
  step "校验 Gitee 发布仓库（$RELEASE_GITEE_OWNER/$RELEASE_GITEE_REPO · v$ver）"
  "$py" "${args[@]}" || return $?
  ok "Gitee 镜像校验通过"
}

main_gitee() {
  local ver="" verify=0 verify_dl=0
  while [ $# -gt 0 ]; do
    case "$1" in
      -h|--help)         usage_from_header "$0" 24; exit 0 ;;
      --verify-only)     verify=1 ;;
      --verify-download) verify_dl=1 ;;
      -*)                die "unknown option: $1 (see --help)" ;;
      *)                 [ -z "$ver" ] || die "多余参数: $1"; ver="$1" ;;
    esac
    shift
  done
  require_repo
  [ -n "$ver" ] || die "缺少版本号（例如 0.15.2）"
  validate_version "$ver"
  if [ "$verify" = 1 ]; then
    local extra=""
    [ "$verify_dl" = 1 ] && extra="--verify-download"
    gitee_verify_stage "$ver" "$extra"
  else
    local notes="dist/RELEASE_NOTES_v${ver}.md"
    [ -f "$notes" ] || die "找不到发行说明: $notes"
    gitee_publish_stage "$ver" "v$ver" "$notes"
  fi
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  main_gitee "$@"
fi
