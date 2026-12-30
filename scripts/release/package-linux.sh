#!/usr/bin/env bash
# ============================================================================
# Mivara (幻屏) — build the Linux packages
# ============================================================================
# Linux-only half of the release pipeline. Rebuilds bin/{app,sender,receiver}
# with the portable flags and produces:
#
#   dist/Mivara-linux-<arch>-<ver>.tar.gz   portable bundle (bundled runtime)
#   dist/Mivara-linux-<arch>.tar.gz         fixed-name copy of the same file
#   dist/mivara_<ver>_<debarch>.deb         Debian/Ubuntu package
#   dist/Mivara-linux-<debarch>.deb         fixed-name copy of the same file
#   dist/SHA256SUMS-linux.txt               sha256sum lines for the four files
#
# The tar.gz is self-contained apart from glibc/X11/desktop libraries: the
# pinned LGPL FFmpeg + SDL + libcurl closure is copied into lib/ and the
# binaries get an $ORIGIN RPATH. The .deb bundles the same private runtime
# closure under /usr/lib/mivara/lib/ (so it does not depend on the distro's
# GPL FFmpeg packages) and is built on Ubuntu 22.04 in CI.
#
# Usage:
#   bash scripts/release/package-linux.sh              # build + package (host arch)
#   LINUX_ARCH=aarch64 bash scripts/release/package-linux.sh
#   bash scripts/release/package-linux.sh --skip-build # package bin/ as-is
#   bash scripts/release/package-linux.sh --ver 0.13.0
#   bash scripts/release/package-linux.sh --no-deb     # portable tar only
#
# The release CI runs this once per architecture: x86_64 on ubuntu-22.04 and
# aarch64 on ubuntu-22.04-arm. A local run can only build the host arch.
#
# Requirements (Debian/Ubuntu host): g++ make pkg-config libx11-dev
# libxrandr-dev libsdl2-dev libsdl2-ttf-dev libxi-dev libxfixes-dev
# libcurl4-openssl-dev patchelf dpkg-dev xz-utils; runtime libxtst6
# (stitch target, loaded with dlopen) and xclip or wl-clipboard (clipboard sync;
# the .deb declares `xclip | wl-clipboard`). The LGPL FFmpeg shared build is
# fetched by scripts/release/fetch-ffmpeg.sh into tmp/ffmpeg-lgpl.
# libcurl is part of the non-system runtime closure: both the portable tar
# and the .deb bundle it under their private lib directories.
# Run `make install-deps` first for the compiler libs.
# ============================================================================

source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib.sh"

LINUX_ARCH="${LINUX_ARCH:-$(uname -m)}"
DEB_ARCH="${DEB_ARCH:-}"
DIST="${DIST:-$ROOT/dist}"
WORK="$DIST/linux"
BUNDLE_DIR=""
TAR_NAME=""
TAR_FIXED=""
DEB_NAME=""
DEB_FIXED=""
SUMS_NAME="SHA256SUMS-linux.txt"

require_linux_host() {
  [ "$(uname -s 2>/dev/null)" = Linux ] \
    || die "Linux 打包只能在 Linux 主机上运行（Windows 请用 CI：.github/workflows/release-linux.yml）"
  command -v make >/dev/null 2>&1 || die "找不到 make"
  command -v g++  >/dev/null 2>&1 || die "找不到 g++"
  command -v patchelf >/dev/null 2>&1 \
    || die "找不到 patchelf（sudo apt-get install patchelf）"
  command -v readelf >/dev/null 2>&1 || die "找不到 readelf（binutils）"
  [ -n "$DEB_ARCH" ] || case "$LINUX_ARCH" in
    x86_64)  DEB_ARCH=amd64 ;;
    aarch64) DEB_ARCH=arm64 ;;
    *) die "未知架构 $LINUX_ARCH（请设置 LINUX_ARCH/DEB_ARCH）" ;;
  esac
}

set_asset_names() {
  local ver="$1"
  BUNDLE_DIR="Mivara-${ver}-linux-${LINUX_ARCH}"
  TAR_NAME="Mivara-linux-${LINUX_ARCH}-${ver}.tar.gz"
  TAR_FIXED="Mivara-linux-${LINUX_ARCH}.tar.gz"
  DEB_NAME="mivara_${ver}_${DEB_ARCH}.deb"
  DEB_FIXED="Mivara-linux-${DEB_ARCH}.deb"
}

# ---------------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------------
linux_portable_flags() {
  # PORTABLE_FLAGS carries -march=x86-64, which only makes sense on x86_64.
  case "$LINUX_ARCH" in
    x86_64) printf '%s' "$PORTABLE_FLAGS" ;;
    *) printf '%s' "-O3 -flto" ;;
  esac
}

build_linux_portable() {
  local flags jobs
  flags="$(linux_portable_flags)"
  step "准备 LGPL FFmpeg 共享构建"
  bash "$RELEASE_SCRIPTS_DIR/fetch-ffmpeg.sh" || die "LGPL FFmpeg 获取失败"
  step "构建 Linux 版本（portable flags）"
  echo "    make clean && make -j$(nproc 2>/dev/null || echo 1) OPT_FLAGS=\"$flags\" && make check"
  jobs="$(nproc 2>/dev/null || echo 1)"
  ( cd "$ROOT" && make clean && make -j"$jobs" OPT_FLAGS="$flags" && make check ) \
    || die "Linux 构建失败"
  ok "bin/app · bin/sender · bin/receiver 已重建（portable flags）"
}

check_linux_binaries() {
  local ver="${1:-$(read_version)}" b flags got
  for b in app sender receiver; do
    [ -x "bin/$b" ] || die "构建产物缺失或不可执行: bin/$b（先运行 make）"
    grep -aq "$ver" "bin/$b" || die "bin/$b 里找不到版本号 $ver —— 构建可能是旧的"
  done
  # The makefile writes bin/portable.stamp only for the default portable
  # flags; NATIVE=1 / custom OPT_FLAGS leave it absent. Never package a
  # host-tuned build (AVX-512 etc. crashes older CPUs).
  flags="$(linux_portable_flags)"
  [ -f bin/portable.stamp ] || die "缺少 bin/portable.stamp：bin/ 不是用 portable flags 构建的（不要用 NATIVE=1；先 make clean && make OPT_FLAGS=\"$flags\"）"
  got="$(tr -d '\r\n' < bin/portable.stamp)"
  [ "$got" = "$flags" ] || die "bin/ 的构建参数是 '$got'，期望 portable flags '$flags'；请 make clean 后重建"
  ok "bin/app · bin/sender · bin/receiver 均为 $ver（portable: $got）"
}

# ---------------------------------------------------------------------------
# Portable bundle
# ---------------------------------------------------------------------------
# Runtime libraries that must come from the host: glibc, the X11/Wayland/GL
# stack, audio services and the desktop/font stack. Everything else (FFmpeg,
# codec backends, SDL2, SDL2_ttf, libstdc++, ...) is bundled so the tar works
# on distros with a different FFmpeg ABI.
is_system_lib() {
  case "$1" in
    # glibc + dynamic loader
    ld-linux*|libc.so.*|libm.so.*|libmvec.so.*|libpthread.so.*|libdl.so.*|\
    librt.so.*|libresolv.so.*|libutil.so.*|libnsl.so.*|libcrypt.so.*|libanl.so.*)
      return 0 ;;
    # X11 / Wayland / OpenGL / DRM (must match the running desktop)
    libX11*|libXext*|libXau*|libXdmcp*|libxcb*|libGL*|libEGL*|libOpenGL*|\
    libGLX*|libGLdispatch*|libdrm*|libgbm*|libwayland*|libxkbcommon*|\
    libXcursor*|libXi*|libXinerama*|libXrandr*|libXScrnSaver*|libXss*|\
    libXxf86vm*|libXfixes*|libXrender*|libSM*|libICE*|libXtst*|libXpresent*|\
    libXv*|libdecor*)
      return 0 ;;
    # system services, compression, i18n and the font/graphics stack
    libdbus-1*|libsystemd*|libudev*|libselinux*|libapparmor*|libcap*|\
    libgcrypt*|libgpg-error*|liblz4*|libzstd*|liblzma*|libbz2*|libz.so.*|\
    libexpat*|libffi*|libpcre*|libpcre2*|libglib-2.0*|libgobject-2.0*|\
    libgio-2.0*|libgmodule-2.0*|libgthread-2.0*|libmount*|libblkid*|\
    libbsd*|libmd*|libicu*|libxml2*|libcairo*|libpango*|libpangocairo*|\
    libpangoft2*|libpixman*|libfontconfig*|libfreetype*|libharfbuzz*|\
    libgraphite2*|libfribidi*|libthai*|libdatrie*|libpng*|libjpeg*|\
    libtiff*|liblcms2*|libbrotli*|librsvg*|libgdk_pixbuf*|libgdk-3*|libgtk-3*)
      return 0 ;;
    # audio
    libasound*|libpulse*|libpulsecommon*|libpipewire*|libjack*|libsndfile*|\
    libFLAC*|libmpg123*|libsamplerate*|libasyncns*)
      return 0 ;;
    # hardware accel (drivers are host-specific)
    libva.so*|libva-drm*|libva-x11*|libvdpau*|libvpl*|libOpenCL*)
      return 0 ;;
  esac
  return 1
}

lib_soname() {
  local lib="$1" soname
  soname="$(readelf -d "$lib" 2>/dev/null \
    | awk '/\(SONAME\)/ { gsub(/[\[\]]/, "", $NF); print $NF; exit }')"
  printf '%s' "${soname:-$(basename "$lib")}"
}

ffmpeg_lib_dir() {
  local dir="${FFMPEG_LGPL_DIR:-$ROOT/tmp/ffmpeg-lgpl}/lib"
  [ -f "$dir/libavcodec.so" ] || [ -f "$dir"/libavcodec.so.* ] \
    || die "缺少 LGPL FFmpeg 共享库: $dir（先运行 bash scripts/release/fetch-ffmpeg.sh）"
  printf '%s' "$dir"
}

# Collect the non-system runtime closure for the given binaries into libdir.
# The LGPL FFmpeg directory is on LD_LIBRARY_PATH so its transitive libraries
# (libavutil, libswresample, ...) are found and bundled too.
bundle_libs_into() {
  local libdir="$1"; shift
  local ffdir queue="" f lib base seen=""
  ffdir="$(ffmpeg_lib_dir)"
  mkdir -p "$libdir"
  queue="$*"
  while [ -n "$queue" ]; do
    set -- $queue
    f="$1"
    shift
    queue="$*"
    while IFS= read -r lib; do
      [ -n "$lib" ] || continue
      base="$(lib_soname "$lib")"
      case " $seen " in *" $base "*) continue ;; esac
      seen="$seen $base"
      is_system_lib "$base" && continue
      cp -Lf "$lib" "$libdir/$base"
      queue="$queue $libdir/$base"
    done < <(
      LD_LIBRARY_PATH="$libdir:$ffdir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        ldd "$f" 2>/dev/null | awk '/=> \// { print $3 }'
    )
  done
  [ -n "$(ls -A "$libdir" 2>/dev/null)" ] \
    || die "没有收集到任何运行时库（ldd 失败？）"
}

patch_rpath_for() {
  local bin_rpath="$1" lib_rpath="$2" libdir="$3"; shift 3
  local f
  for f in "$@"; do
    patchelf --set-rpath "$bin_rpath" "$f" \
      || die "patchelf 失败: $f"
  done
  # DT_RUNPATH is not inherited, so every bundled library resolves its own
  # direct dependencies from its own directory. This is what makes transitive
  # lookups such as libavcodec -> libswresample find the bundled copy.
  for f in "$libdir"/*; do
    [ -e "$f" ] || continue
    patchelf --set-rpath "$lib_rpath" "$f" || die "patchelf 失败: $f"
  done
}

bundle_runtime_libs() {
  local stage="$1"
  step "收集运行时库（LGPL FFmpeg / SDL / 编解码后端）"
  bundle_libs_into "$stage/lib" "bin/app" "bin/sender" "bin/receiver"
  ok "已打包 $(ls -1 "$stage/lib" | wc -l) 个运行时库"
}

patch_rpath() {
  local stage="$1"
  patch_rpath_for '$ORIGIN/../lib' '$ORIGIN' "$stage/lib" \
    "$stage/bin/app" "$stage/bin/sender" "$stage/bin/receiver"
}

stage_portable() {
  local stage="$1"
  rm -rf "$stage"
  mkdir -p "$stage/bin"
  step "组装便携包"
  cp -f bin/app bin/sender bin/receiver "$stage/bin/"
  cp -f README.md README_EN.md LICENSE SECURITY.md THIRD-PARTY-NOTICES.md "$stage/"
  cp -R LICENSES docs "$stage/"
  cp -f res/mivara-256.png "$stage/mivara.png"
  cp -f res/mivara.desktop "$stage/mivara.desktop"
  cp -f scripts/linux/install.sh "$stage/install.sh"
  chmod 755 "$stage/bin/"* "$stage/install.sh"
  ln -sfn bin/app "$stage/mivara"

  bundle_runtime_libs "$stage"
  patch_rpath "$stage"

  # Fail closed if any bundled dependency cannot be resolved from the bundle
  # or the host.
  local b out
  for b in app sender receiver; do
    out="$(ldd "$stage/bin/$b" 2>&1)" || die "ldd 失败: $b"
    printf '%s\n' "$out" | grep -q 'not found' \
      && die "便携包缺少依赖: $(printf '%s\n' "$out" | grep 'not found' | head -3 | tr '\n' ' ')"
  done
  ok "便携包依赖自检通过"
}

package_tar() {
  local tar_opts=()
  if [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    tar_opts=(--sort=name --mtime="@$SOURCE_DATE_EPOCH" --owner=0 --group=0 --numeric-owner)
  fi
  step "生成 tar.gz"
  tar "${tar_opts[@]}" -cf - -C "$WORK" "$BUNDLE_DIR" | gzip -9n > "$DIST/$TAR_NAME" \
    || die "tar 失败"
  cp -f "$DIST/$TAR_NAME" "$DIST/$TAR_FIXED"
  cmp -s "$DIST/$TAR_NAME" "$DIST/$TAR_FIXED" || die "固定名 tar 副本不一致"
  ok "$TAR_NAME ($(du -h "$DIST/$TAR_NAME" | cut -f1))"
}

# ---------------------------------------------------------------------------
# Debian package
# ---------------------------------------------------------------------------
deb_depends() {
  local root="$1" ver="$2"
  local bins=("$root/usr/lib/mivara/app" "$root/usr/lib/mivara/sender" \
              "$root/usr/lib/mivara/receiver")
  local root_abs lib real pkg pkgver deps="" seen="" pkglist=""
  root_abs="$(readlink -f "$root")"

  # The LGPL FFmpeg and other private runtime libraries are bundled inside the
  # package itself (/usr/lib/mivara/lib), so they must not become Depends.
  # Map only the remaining (host/system) ldd results back to Debian packages,
  # resolving symlinks first because dpkg -S indexes real files.
  while IFS= read -r lib; do
    [ -n "$lib" ] || continue
    real="$(readlink -f "$lib" 2>/dev/null || printf '%s' "$lib")"
    case "$real" in
      "$root_abs"/*) continue ;;
    esac
    # Ubuntu 22.04 is usr-merged: ldd may print /usr/lib/... while the dpkg
    # database still records /lib/... (or vice versa), so try both spellings
    # plus the resolved target.
    pkg=""
    for cand in "$lib" "$real" "/${real#/usr/}" "/usr${real}"; do
      [ -n "$cand" ] || continue
      pkg="$(dpkg -S "$cand" 2>/dev/null \
        | awk -F: '/^[A-Za-z0-9][A-Za-z0-9+.-]*:/ { print $1; exit }')"
      [ -n "$pkg" ] && break
    done
    if [ -z "$pkg" ]; then
      die "无法把 $real 映射到 Debian 包；deb 的 Depends 会不完整。"
    fi
    case " $seen " in *" $pkg "*) continue ;; esac
    seen="$seen $pkg"
    pkglist="$pkglist $pkg"
  done < <(ldd "${bins[@]}" 2>/dev/null | awk '/=> \// { print $3 }' | sort -u)

  for pkg in $(printf '%s\n' $pkglist | sort -u); do
    pkgver="$(dpkg-query -W -f='${Version}' "$pkg" 2>/dev/null || true)"
    if [ -n "$pkgver" ]; then
      deps="${deps}${deps:+, }$pkg (>= $pkgver)"
    else
      deps="${deps}${deps:+, }$pkg"
    fi
  done
  [ -n "$deps" ] || die "无法计算 deb 依赖"
  # libXtst is loaded at runtime with dlopen (stitch target), so ldd cannot
  # see it. Declare it explicitly.
  case ", $deps," in
    *", libxtst6"*) ;;
    *) deps="$deps, libxtst6" ;;
  esac
  # Clipboard sync executes a clipboard tool (src/transfer/clipboard.cpp: xclip
  # or xsel on X11, wl-clipboard on Wayland), which is not an ELF dependency
  # either. `xclip | wl-clipboard` lets apt pick one.
  case ", $deps," in
    *", xclip | wl-clipboard"*) ;;
    *) deps="$deps, xclip | wl-clipboard" ;;
  esac
  printf '%s' "$deps"
}

write_deb_copyright() {
  local dst="$1/usr/share/doc/mivara/copyright"
  mkdir -p "$(dirname "$dst")"
  cat > "$dst" <<'EOF'
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: Mivara
Source: https://github.com/wzy-777/Mivara

Files: *
Copyright: 2026 wzy-777
License: AGPL-3.0-or-later
 Mivara is free software licensed under the GNU Affero General Public License,
 version 3 or any later version.
 The full license text is installed as /usr/share/doc/mivara/LICENSE and is
 available at https://www.gnu.org/licenses/agpl-3.0.html.

Files: usr/lib/mivara/lib/libav* usr/lib/mivara/lib/libsw*
Copyright: FFmpeg developers
License: LGPL-3.0-or-later
 The LGPL FFmpeg shared libraries are dynamically linked by sender/receiver.
 LGPLv3 incorporates GPLv3 terms; both texts are installed under
 /usr/share/doc/mivara/LICENSES/ and also at /usr/share/common-licenses/LGPL-3
 and /usr/share/common-licenses/GPL-3.
 See /usr/share/doc/mivara/THIRD-PARTY-NOTICES.md for source and other notices.
EOF
  chmod 644 "$dst"
}

stage_deb() {
  local root="$1" ver="$2" deps size
  rm -rf "$root"
  step "组装 Debian 包"
  install -Dm755 bin/app      "$root/usr/lib/mivara/app"
  install -Dm755 bin/sender   "$root/usr/lib/mivara/sender"
  install -Dm755 bin/receiver "$root/usr/lib/mivara/receiver"

  step "收集运行时库（Debian 包内私有 lib/）"
  bundle_libs_into "$root/usr/lib/mivara/lib" \
    "$root/usr/lib/mivara/app" "$root/usr/lib/mivara/sender" \
    "$root/usr/lib/mivara/receiver"
  patch_rpath_for '$ORIGIN/lib' '$ORIGIN' "$root/usr/lib/mivara/lib" \
    "$root/usr/lib/mivara/app" "$root/usr/lib/mivara/sender" \
    "$root/usr/lib/mivara/receiver"
  ok "deb 已打包 $(ls -1 "$root/usr/lib/mivara/lib" | wc -l) 个私有运行时库"

  mkdir -p "$root/usr/bin"
  ln -sfn ../lib/mivara/app      "$root/usr/bin/mivara"
  ln -sfn ../lib/mivara/sender   "$root/usr/bin/mivara-sender"
  ln -sfn ../lib/mivara/receiver "$root/usr/bin/mivara-receiver"

  install -Dm644 res/mivara.desktop \
    "$root/usr/share/applications/mivara.desktop"
  install -Dm644 res/mivara-256.png \
    "$root/usr/share/icons/hicolor/256x256/apps/mivara.png"

  local doc="$root/usr/share/doc/mivara"
  install -d "$doc"
  install -m644 README.md README_EN.md LICENSE SECURITY.md \
    THIRD-PARTY-NOTICES.md "$doc/"
  cp -R LICENSES docs "$doc/"
  write_deb_copyright "$root"

  deps="$(deb_depends "$root" "$ver")"
  size="$(du -sk --apparent-size "$root" | cut -f1)"

  mkdir -p "$root/DEBIAN"
  cat > "$root/DEBIAN/control" <<EOF
Package: mivara
Version: $ver
Architecture: $DEB_ARCH
Maintainer: Mivara <wzy-777@users.noreply.github.com>
Installed-Size: $size
Depends: $deps
Recommends: fonts-noto-cjk | fonts-wqy-microhei | fonts-wqy-zenhei
Section: net
Priority: optional
Homepage: https://mivara.link/
Description: LAN screen mirroring and wireless second display
 Mivara mirrors a computer's screen over the local network and can use
 another computer as a second display. It discovers peers with SSDP,
 streams H.264/H.265/AV1 video and offers a two-way file browser.
 .
 This package contains the GUI launcher (mivara), the sender and the
 receiver. Extend mode requires Windows on the sender side; Linux supports
 mirroring, receiving and file transfer.
EOF
  chmod 644 "$root/DEBIAN/control"
  if [ -n "${SOURCE_DATE_EPOCH:-}" ]; then
    find "$root" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
  fi
  ok "Depends: $deps"
}

package_deb() {
  step "生成 .deb"
  if dpkg-deb --help 2>&1 | grep -q -- '--root-owner-group'; then
    dpkg-deb --build --root-owner-group "$WORK/deb-root" "$DIST/$DEB_NAME" >/dev/null \
      || die "dpkg-deb 失败"
  else
    dpkg-deb --build "$WORK/deb-root" "$DIST/$DEB_NAME" >/dev/null \
      || die "dpkg-deb 失败"
  fi
  cp -f "$DIST/$DEB_NAME" "$DIST/$DEB_FIXED"
  cmp -s "$DIST/$DEB_NAME" "$DIST/$DEB_FIXED" || die "固定名 deb 副本不一致"
  ok "$DEB_NAME ($(du -h "$DIST/$DEB_NAME" | cut -f1))"
}

# ---------------------------------------------------------------------------
# Checksums + verification
# ---------------------------------------------------------------------------
write_linux_sums() {
  ( cd "$DIST" && sha256sum "$TAR_NAME" "$TAR_FIXED" "$DEB_NAME" "$DEB_FIXED" \
      > "$SUMS_NAME" ) || die "生成 $SUMS_NAME 失败"
}

verify_linux_packages() {
  local ver="$1" b out
  step "校验 Linux 产物"
  ( cd "$DIST" && sha256sum -c "$SUMS_NAME" >/dev/null ) \
    || die "SHA256SUMS-linux.txt 校验失败"

  # Redirect the listings instead of piping into grep -q: with pipefail a
  # grep that exits on the first match can SIGPIPE the producer and make the
  # whole pipeline look like a failure.
  tar -tzf "$DIST/$TAR_NAME" > "$WORK/tar-list.txt" || die "tar 列表读取失败"
  grep -qx "$BUNDLE_DIR/bin/app" "$WORK/tar-list.txt" \
    || die "tar 包缺少 bin/app"
  grep -qx "$BUNDLE_DIR/install.sh" "$WORK/tar-list.txt" \
    || die "tar 包缺少 install.sh"
  grep -q "^$BUNDLE_DIR/lib/libav" "$WORK/tar-list.txt" \
    || die "tar 包没有打包 FFmpeg 运行时库（lib/ 为空？）"
  if grep -qiE 'libx264|libx265' "$WORK/tar-list.txt"; then
    die "tar 包中出现了 GPL 编码库（libx264/libx265）"
  fi

  if [ -f "$DIST/$DEB_NAME" ]; then
    dpkg-deb --info "$DIST/$DEB_NAME" > "$WORK/deb-info.txt" \
      || die "deb 信息读取失败"
    grep -q "Version: $ver" "$WORK/deb-info.txt" \
      || die "deb 的 Version 不是 $ver"
    dpkg-deb -c "$DIST/$DEB_NAME" > "$WORK/deb-list.txt" \
      || die "deb 文件列表读取失败"
    grep -q './usr/lib/mivara/app' "$WORK/deb-list.txt" \
      || die "deb 缺少 /usr/lib/mivara/app"
    grep -q './usr/lib/mivara/lib/libavcodec.so' "$WORK/deb-list.txt" \
      || die "deb 缺少私有 LGPL FFmpeg 库"
    if grep -qiE 'libx264|libx265' "$WORK/deb-list.txt"; then
      die "deb 中出现了 GPL 编码库（libx264/libx265）"
    fi
    grep -q './usr/share/applications/mivara.desktop' "$WORK/deb-list.txt" \
      || die "deb 缺少桌面入口"
  fi

  for b in app sender receiver; do
    grep -aq "$ver" "$WORK/$BUNDLE_DIR/bin/$b" \
      || die "打包后的 bin/$b 缺少版本号 $ver"
    out="$(ldd "$WORK/$BUNDLE_DIR/bin/$b" 2>&1)" || die "ldd 失败: $b"
    printf '%s\n' "$out" | grep -q 'not found' \
      && die "打包后的 bin/$b 仍缺少依赖"
  done
  ok "tar.gz / deb / SHA256SUMS-linux.txt 校验通过"
}

package_linux() {
  local ver="$1" no_deb="${2:-0}"
  set_asset_names "$ver"
  mkdir -p "$DIST"
  rm -rf "$WORK"
  mkdir -p "$WORK"
  # Never let a previous run's package survive into this one's checksums.
  rm -f "$DIST/$TAR_NAME" "$DIST/$TAR_FIXED" \
        "$DIST/$DEB_NAME" "$DIST/$DEB_FIXED" "$DIST/$SUMS_NAME"

  stage_portable "$WORK/$BUNDLE_DIR"
  package_tar

  if [ "$no_deb" = 1 ]; then
    warn "跳过 .deb（--no-deb）"
    # Keep the checksum file limited to the files that actually exist.
    ( cd "$DIST" && sha256sum "$TAR_NAME" "$TAR_FIXED" > "$SUMS_NAME" )
  else
    stage_deb "$WORK/deb-root" "$ver"
    package_deb
    write_linux_sums
  fi

  verify_linux_packages "$ver"
}

main_package_linux() {
  local ver="" skip_build=0 no_deb=0
  while [ $# -gt 0 ]; do
    case "$1" in
      -h|--help)   usage_from_header "$0" 36; exit 0 ;;
      --skip-build) skip_build=1 ;;
      --no-deb)    no_deb=1 ;;
      --ver)       shift; ver="${1:-}" ;;
      -*)          die "unknown option: $1 (see --help)" ;;
      *)           die "多余参数: $1" ;;
    esac
    shift
  done
  require_repo
  require_linux_host
  if [ "$no_deb" = 0 ]; then
    command -v dpkg-deb >/dev/null 2>&1 \
      || die "找不到 dpkg-deb（sudo apt-get install dpkg-dev）"
    command -v dpkg >/dev/null 2>&1 \
      || die "找不到 dpkg（sudo apt-get install dpkg-dev）"
  fi
  ver="${ver:-$(read_version)}"
  validate_version "$ver"

  if [ "$skip_build" = 1 ]; then
    warn "跳过构建（--skip-build），复用 bin/ 里的二进制"
    check_linux_binaries "$ver"
  else
    build_linux_portable
    check_linux_binaries "$ver"
  fi

  package_linux "$ver" "$no_deb"

  step "Linux 打包完成"
  printf '  便携包 : dist/%s\n' "$TAR_NAME"
  printf '  固定名 : dist/%s\n' "$TAR_FIXED"
  if [ "$no_deb" = 0 ]; then
    printf '  deb    : dist/%s\n' "$DEB_NAME"
    printf '  固定名 : dist/%s\n' "$DEB_FIXED"
  fi
  printf '  校验和 : dist/%s\n' "$SUMS_NAME"
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
  main_package_linux "$@"
fi
