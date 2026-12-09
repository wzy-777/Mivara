#!/usr/bin/env bash
# ============================================================================
# Mivara (幻屏) — generate the offline Ed25519 update-signing key
# ============================================================================
# Creates:
#   $MIVARA_UPDATE_KEY (default ~/.config/mivara/update-signing.key)  secret
#   src/update/update_pubkey.h                                                public
#
# The secret key is 64 bytes as 128 hex chars, mode 0600. Keep it offline and
# back it up: losing it means future releases cannot be signed for existing
# clients. Never commit it. The public header IS committed.
#
# Run this once per signing identity. To rotate, generate a new key, append
# the new public key to src/update/update_pubkey.h while keeping the old one, sign
# the transition release with the OLD key, then remove the old key later.
#
# Flags: --force is intentionally NOT supported; the tool refuses to overwrite
# an existing secret key.
# ============================================================================
set -euo pipefail

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib.sh"

KEY="${MIVARA_UPDATE_KEY:-$HOME/.config/mivara/update-signing.key}"
PUB="$ROOT/src/update/update_pubkey.h"

require_repo
build_sign_tool

step "生成更新签名密钥"
[ -d "$(dirname "$KEY")" ] || mkdir -p "$(dirname "$KEY")"
chmod 700 "$(dirname "$KEY")" 2>/dev/null || true
if [ -e "$KEY" ]; then
  die "密钥已存在：$KEY（不会覆盖；如需轮换请先备份并手动移除）"
fi
"$UPD_SIGN_BIN" keygen "$KEY" "$PUB"
chmod 600 "$KEY" 2>/dev/null || true
ok "私钥: $KEY（请离线备份，切勿提交）"
ok "公钥: $PUB（请提交）"
printf '  公钥: '
"$UPD_SIGN_BIN" pubkey "$KEY"
