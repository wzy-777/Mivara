# Third-party notices / 第三方组件声明

Mivara (幻屏) is free and open-source software licensed under AGPL-3.0-or-later — see [LICENSE](LICENSE). This file lists the third-party components bundled with or linked into Mivara's binaries and installer. It does not change, replace or extend the licenses of those components; each component remains under its own terms.

Mivara（幻屏）是采用 AGPL-3.0-or-later 许可的开源软件，详见 [LICENSE](LICENSE)。本文件列出随 Mivara 二进制或安装包分发、或与其链接的第三方组件。本文件不改变、不替代也不扩展这些组件自身的许可条款，各组件仍适用其各自的许可证。

## FFmpeg (libavcodec / libavutil / libswscale) / FFmpeg

- **License / 许可证**: **LGPL-3.0-or-later** (GNU Lesser General Public License v3 or later). All release binaries link the pinned **LGPL shared build** from FFmpeg-Builds (`autobuild-2026-12-23-12-40`, FFmpeg `n9.1-56-ge31618adba`). The build uses `--enable-version3 --enable-shared` with `--disable-libx264 --disable-libx265` (no `--enable-gpl`); no GPL-only FFmpeg components (libx264/libx265/xvid/etc.) are included. / 所有发布二进制链接 FFmpeg-Builds 的固定 **LGPL 共享构建**（`autobuild-2026-12-23-12-40`，FFmpeg `n9.1-56-ge31618adba`）。该构建使用 `--enable-version3 --enable-shared`，并禁用 `libx264`/`libx265`（未启用 `--enable-gpl`），不包含 x264/x265/xvid 等 GPL-only 组件。
- **Dynamic linking / 动态链接**: libavcodec, libavutil and libswscale are separate shared libraries (Windows: `avcodec-63.dll`, `avutil-61.dll`, `swscale-10.dll` and `swresample-7.dll` next to the executables; Linux: `lib/` in the portable tarball or `/usr/lib/mivara/lib` in the `.deb`). Users may replace these shared libraries with a compatible modified version subject to the LGPL. / libavcodec、libavutil、libswscale 为独立共享库（Windows：可执行文件旁的 `avcodec-63.dll`、`avutil-61.dll`、`swscale-10.dll` 与 `swresample-7.dll`；Linux：便携包 `lib/` 或 `.deb` 的 `/usr/lib/mivara/lib`）。用户可按 LGPL 条款替换为兼容的修改版本。
- **License text / 许可证全文**: [`LICENSES/LGPL-3.0-or-later`](LICENSES/LGPL-3.0-or-later) (LGPLv3 incorporates GPLv3 terms; the GPLv3 text is in [`LICENSES/GPL-3.0-or-later`](LICENSES/GPL-3.0-or-later)); both ship with the installer and Linux packages. / [`LICENSES/LGPL-3.0-or-later`](LICENSES/LGPL-3.0-or-later)（LGPLv3 援引 GPLv3 条款，GPLv3 全文见 [`LICENSES/GPL-3.0-or-later`](LICENSES/GPL-3.0-or-later)）；两者随安装包与 Linux 包分发。
- **Corresponding source / 对应源码**: Mivara does not modify FFmpeg and does not vendor its source. The exact upstream FFmpeg revision is `e31618adba` (<https://github.com/FFmpeg/FFmpeg/tree/e31618adba>; upstream sources <https://ffmpeg.org/download.html>), built by the public FFmpeg-Builds scripts at tag `autobuild-2026-12-23-12-40` (<https://github.com/FFmpeg-Builds/FFmpeg-Builds>). The exact binary archives and their SHA-256 checksums are pinned in `scripts/release/fetch-ffmpeg.sh`. / Mivara 不修改 FFmpeg，也不内置其源码。对应上游 FFmpeg 版本为 `e31618adba`（<https://github.com/FFmpeg/FFmpeg/tree/e31618adba>；上游源码 <https://ffmpeg.org/download.html>），由公开的 FFmpeg-Builds 脚本在标签 `autobuild-2026-12-23-12-40` 构建（<https://github.com/FFmpeg-Builds/FFmpeg-Builds>）。确切的二进制包与 SHA-256 校验值固定在 `scripts/release/fetch-ffmpeg.sh` 中。
- **Other libraries inside the FFmpeg shared build / FFmpeg 共享构建内部的其他库**: the FFmpeg-Builds LGPL shared build statically links permissively/LGPL-licensed codec libraries, including **OpenH264** (BSD-2-Clause, <https://github.com/cisco/openh264>), **Kvazaar** (BSD-3-Clause, <https://github.com/ultravideo/kvazaar>), **SVT-AV1** (BSD-3-Clause Clear, <https://github.com/AOMediaCodec/SVT-AV1>), **libaom** (BSD-2-Clause + AOM Patent License 1.0, <https://aomedia.googlesource.com/aom/>) and **dav1d** (BSD-2-Clause, <https://code.videolan.org/videolan/dav1d>), plus other LGPL/BSD-compatible dependencies from the same build. Their notices are provided here; the full LGPLv3 text is in `LICENSES/LGPL-3.0-or-later`. / FFmpeg-Builds LGPL 共享构建静态链接了宽松/LGPL 许可的编解码库，包括 **OpenH264**、**Kvazaar**、**SVT-AV1**、**libaom**、**dav1d** 等，以及同一次构建中的其他 LGPL/BSD 兼容依赖。其声明见上方链接；LGPLv3 全文见 `LICENSES/LGPL-3.0-or-later`。
- **Encoders used by Mivara / Mivara 使用的编码器**: H.264 — `libopenh264` (software) or NVENC/QSV/AMF/VAAPI (hardware); H.265 — `libkvazaar` (software) or NVENC/QSV/AMF/VAAPI; AV1 — `libsvtav1`/`libaom-av1` (software) or NVENC/QSV/AMF/VAAPI. Mivara does not use libx264 or libx265. / H.264 使用 `libopenh264` 或 NVENC/QSV/AMF/VAAPI；H.265 使用 `libkvazaar` 或 NVENC/QSV/AMF/VAAPI；AV1 使用 `libsvtav1`/`libaom-av1` 或 NVENC/QSV/AMF/VAAPI。Mivara 不使用 libx264 或 libx265。

## Virtual Display Driver (MttVDD) / 虚拟显示驱动（MttVDD）

- **License / 许可证**: MIT License, Copyright (c) 2024 Virtual Display.
- **Source / 源码**: <https://github.com/VirtualDrivers/Virtual-Display-Driver>
- **Full notice / 完整声明**: [`vdd/LICENSE`](vdd/LICENSE).
- Bundled versions / 随包版本: Windows 11 ships upstream **26.12.3** (`vdd/SignedDrivers/{x86,ARM64}/VDD`); Windows 10 ships the upstream **25.7.23** package (`vdd/SignedDrivers/win10/{x86,ARM64}/VDD`, x64 binaries identical to 24.12.24). Both are SignPath-signed by the upstream project; see its release pages. / Windows 11 使用上游 **26.12.3**（`vdd/SignedDrivers/{x86,ARM64}/VDD`）；Windows 10 使用上游 **25.7.23** 驱动包（`vdd/SignedDrivers/win10/{x86,ARM64}/VDD`，其 x64 二进制与 24.12.24 相同）。两者均由上游项目通过 SignPath 签名，详见其 Release 页面。
- The installer packages both the x86/AMD64 and ARM64 driver packages for each OS generation; `install_vdd.ps1` picks the directory that matches the machine and OS build. / 安装包包含两代系统的 x86/AMD64 与 ARM64 驱动包，`install_vdd.ps1` 会按当前机器架构与系统版本选择目录。
- The driver is required for extend mode. / 扩展模式需要该驱动。

## SDL2 and SDL2_ttf / SDL2 与 SDL2_ttf

- **License / 许可证**: zlib license.
- **Source / 源码**: <https://www.libsdl.org/>
- SDL2 is used by the GUI and receiver for windowing, rendering and text; SDL2_ttf provides TrueType font rendering. / SDL2 用于 GUI 与接收端的窗口、渲染和文本显示；SDL2_ttf 提供 TrueType 字体渲染。
- Windows builds take SDL2 from MSYS2, which packages **sdl2-compat**: `SDL2.dll` is a compatibility layer that loads `SDL3.dll` at runtime. Both are zlib-licensed and both are bundled in the installer. / Windows 构建使用 MSYS2 的 SDL2 包，即 **sdl2-compat**：`SDL2.dll` 是兼容层，运行时会加载 `SDL3.dll`。两者均为 zlib 许可证，安装包会一并分发。
- Windows runtime DLLs are bundled in the installer. The Linux portable tarball bundles the SDL2/SDL2_ttf shared libraries in `lib/`; the `.deb` bundles them under `/usr/lib/mivara/lib`. / Windows 运行时 DLL 随安装包一并分发；Linux 便携包在 `lib/` 中内置 SDL2/SDL2_ttf 共享库，`.deb` 也内置在 `/usr/lib/mivara/lib`。

## libcurl / libcurl

- **License / 许可证**: curl license (MIT-like), Copyright (c) Daniel Stenberg and contributors. / curl 许可证（类 MIT），版权归 Daniel Stenberg 及贡献者所有。
- **Source / 源码**: <https://curl.se/> / <https://github.com/curl/curl>
- The POSIX GUI (`app`) links libcurl for the in-app update check and Linux download; Windows uses WinHTTP instead and does not link libcurl. / POSIX 版本的 `app` 链接 libcurl 用于应用内更新检查与 Linux 下载；Windows 使用 WinHTTP，不链接 libcurl。
- The Linux portable tarball bundles `libcurl.so.4` and its non-system closure in `lib/`; the `.deb` bundles the same closure. Each library remains under its own license. / Linux 便携包在 `lib/` 中内置 `libcurl.so.4` 及其非系统依赖闭包；`.deb` 同样内置这些库。各库仍适用其各自许可证。

## TweetNaCl / TweetNaCl

- **License / 许可证**: public domain (released by its authors). / 公有领域（由其作者发布）。
- **Source / 源码**: <https://tweetnacl.cr.yp.to/> (2014-04-27), vendored verbatim as `src/update/tweetnacl.c` / `src/update/tweetnacl.h`. / 以 2014-04-27 版本原样内置为 `src/update/tweetnacl.c` / `src/update/tweetnacl.h`。
- Used only for Ed25519 verification of the signed update manifest (`latest.json`); the signing tool uses the same code and is not shipped. / 仅用于更新清单（`latest.json`）的 Ed25519 验签；签名工具使用同一份代码，不随发布包分发。
- **Notice / 声明**: [`LICENSES/TweetNaCl`](LICENSES/TweetNaCl). / [`LICENSES/TweetNaCl`](LICENSES/TweetNaCl)。

## devcon.exe

- A Microsoft Windows Driver Kit tool used by `vdd/install_vdd.ps1` and `vdd/install_vdd2.ps1` to create the root-enumerated device. / 这是 Microsoft Windows Driver Kit 提供的工具，由 `vdd/install_vdd.ps1` 与 `vdd/install_vdd2.ps1` 用于创建根枚举设备。
- Redistribution is governed by the Microsoft WDK license; verify before redistributing. / 其再分发受 Microsoft WDK 许可证约束；再分发前请自行核实。

## Windows runtime DLLs / Windows 运行时 DLL

- `make copy-dlls` copies the pinned LGPL FFmpeg DLLs plus the MinGW-w64 runtime closure into `bin/`, and the installer ships it. Depending on the build machine this includes the GCC runtime libraries (`libstdc++-6.dll`, `libgcc_s_seh-1.dll`, `libwinpthread-1.dll` — the GCC runtime libraries carry the GCC Runtime Library Exception) and SDL2_ttf's transitive dependencies (typically FreeType, HarfBuzz, Graphite2, libpng, zlib, bzip2, Brotli, GLib, gettext/libintl and libiconv). Each remains under its own license. / `make copy-dlls` 会把固定的 LGPL FFmpeg DLL 与 MinGW-w64 运行时闭包复制到 `bin/`，安装包会一并分发。具体清单取决于构建机，通常包括 GCC 运行时库（`libstdc++-6.dll`、`libgcc_s_seh-1.dll`、`libwinpthread-1.dll`，其中 GCC 运行时库带有 GCC Runtime Library Exception）以及 SDL2_ttf 的传递依赖（常见为 FreeType、HarfBuzz、Graphite2、libpng、zlib、bzip2、Brotli、GLib、gettext/libintl、libiconv）。各组件仍适用其各自的许可证。
- Run `make copy-dlls` when preparing a release and ship the matching notices; it resolves the closure with `objdump` and additionally copies `SDL3.dll` when `SDL2.dll` is sdl2-compat. / 发布前请运行 `make copy-dlls` 并随附相应的许可证声明；该目标用 `objdump` 解析依赖闭包，并在 `SDL2.dll` 为 sdl2-compat 时额外复制 `SDL3.dll`。

## Linux bundled runtime libraries / Linux 内置运行时库

- The portable tarball's `lib/` and the `.deb`'s `/usr/lib/mivara/lib/` contain the non-system library closure (the pinned LGPL FFmpeg shared libraries, SDL2/SDL2_ttf, libcurl, and the GCC runtime). Each library remains under its own license. The exact set is generated by `scripts/release/package-linux.sh` and can be listed with `ls lib/` after extracting the tarball. / 便携包的 `lib/` 与 `.deb` 的 `/usr/lib/mivara/lib/` 包含非系统库闭包（固定版本 LGPL FFmpeg 共享库、SDL2/SDL2_ttf、libcurl 与 GCC 运行时）。各库仍适用其各自的许可证。具体清单由 `scripts/release/package-linux.sh` 生成，解压后可用 `ls lib/` 查看。

## Corrections / 更正

Questions or corrections: please open a [release repository issue](https://github.com/wzy-777/Mivara-Releases/issues).

如有疑问或需要更正，请提交[发布仓库 issue](https://github.com/wzy-777/Mivara-Releases/issues)。
