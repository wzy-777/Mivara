# Installation & Requirements

> [Docs index](../README.md) · [Back to README](../../README_EN.md) · [中文](../zh/building.md)

This page covers Mivara's system requirements, installing the official Windows and Linux packages, verifying and updating them, and building from source. Mivara is open-source software licensed under **AGPL-3.0-or-later**; the source code is at the [GitHub repository](https://github.com/wzy-777/Mivara). Installing the virtual display driver required by extend mode is covered in [Virtual Display Driver](virtual-display.md).

## Requirements

| Platform | Version | Notes |
|----------|---------|-------|
| Windows | Windows 10 1903+ / Windows 11 (x64) | Installer bundles the runtime DLLs and LGPL FFmpeg shared libraries |
| Linux | Ubuntu 22.04 / other glibc 2.35+ X11 desktops | The `.deb` targets Ubuntu 22.04; other distros use the portable `.tar.gz` |

- `sender` and `app` embed a `requireAdministrator` manifest and need one UAC confirmation at launch; `receiver` does not run elevated.
- Extend mode relies on the Windows virtual display driver (MttVDD), offered by the installer; see [Virtual Display Driver](virtual-display.md).
- No official macOS release is provided; see [Building from source](#building-from-source).

## Windows installation

1. Download `Mivara-Setup.exe` from the [release repository](https://github.com/wzy-777/Mivara-Releases/releases/latest/download/Mivara-Setup.exe), the [Gitee mirror](https://gitee.com/Zhiyuan_WZY/Mivara-Releases/releases) or the [website](https://mivara.link/#download) (a specific version can also be selected).
2. Run the installer. It is not code-signed, so SmartScreen may show "Windows protected your PC" or "Publisher: Unknown"; verify the SHA-256 first, then choose "More info → Run anyway".
3. Launch Mivara after installation. A new receiver install has auto-receive enabled; on the sender choose a device under "Connect device" to cast, extend or stitch.

### Verifying the installer

The `SHA256SUMS.txt` published with the same release lists the SHA-256 of every asset. Check it in PowerShell:

```powershell
Get-FileHash "$HOME\Downloads\Mivara-Setup.exe" -Algorithm SHA256
```

The output must match the `Mivara-Setup.exe` line in `SHA256SUMS.txt` (case-insensitive). Do not run the installer if it differs; download it again.

## Prebuilt Linux packages

| File | Target | Notes |
|------|--------|-------|
| `Mivara-linux-x86_64.tar.gz` | x86_64, glibc 2.35+ X11 desktop | Portable bundle with LGPL FFmpeg, SDL2, libcurl and other runtime libraries |
| `Mivara-linux-aarch64.tar.gz` | ARM64 (aarch64), glibc 2.35+ X11 desktop | Portable bundle with the runtime libraries |
| `Mivara-linux-amd64.deb` | x86_64 Ubuntu 22.04 | Debian package with the runtime libraries |
| `Mivara-linux-arm64.deb` | ARM64 Ubuntu 22.04 | Debian package with the runtime libraries |

Debian / Ubuntu:

```bash
sudo apt install ./Mivara-linux-amd64.deb
# ARM64:
sudo apt install ./Mivara-linux-arm64.deb
```

Other distros use the portable bundle:

```bash
tar -xzf Mivara-linux-x86_64.tar.gz
cd Mivara-linux-x86_64
./install.sh          # installs to ~/.local by default
sudo ./install.sh     # or install to /usr/local
```

- The portable bundle needs glibc 2.35+ and an X11 desktop; the `.deb` targets the Ubuntu 22.04 ABI only.
- Clipboard sync also needs `xclip` (X11) or `wl-clipboard` (Wayland): the `.deb` installs `xclip | wl-clipboard` automatically; portable-bundle users must install one.
- Extend mode needs a Windows sender; Linux can act as the receiver, sender (casting/file transfer) and both stitch roles.

## Updates and verification

- In-app Settings → Software Update reads the Ed25519-signed `latest.json`, trying the GitHub release repository, Gitee mirror and website mirror in order, and verifies it with the pinned public key; downloaded packages are checked against the signed SHA-256 and size.
- If GitHub is unreachable, the updater falls back to the Gitee release attachments or the `mivara.link/downloads/` mirror.
- For manual downloads, trust the checksums and signed manifest in the release repository; all fixed-name assets and `latest.json` come from the same release.
- See [SECURITY.md](../../SECURITY.md) for safe-use guidance and connection authorization; see [THIRD-PARTY-NOTICES.md](../../THIRD-PARTY-NOTICES.md) for third-party components and licenses.

## Building from source

Mivara is open source under AGPL-3.0-or-later; the complete source is at <https://github.com/wzy-777/Mivara>. You need a C++17 toolchain (g++) and GNU make; on Linux run `make install-deps` first to install SDL2, SDL2_ttf and other dependencies; on Windows build from an MSYS2 MinGW64 shell.

```bash
git clone https://github.com/wzy-777/Mivara.git
cd Mivara
make fetch-ffmpeg   # download the pinned LGPL FFmpeg shared build into tmp/ffmpeg-lgpl
make                # build bin/sender, bin/receiver, bin/app
```

The default build uses portable compiler flags and writes the binaries to `bin/`; `make check` verifies the build environment and sources. Do not build binaries for distribution with `make NATIVE=1` (it tunes for the host CPU and may crash with an illegal instruction on other machines).
