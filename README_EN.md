# Mivara

[中文](README.md) | English

**Zero-config LAN casting · Wireless second monitor**

*For you who work across two computers and two screens.*

Turn any computer on your LAN into a second screen. The sender captures and streams its display; the receiver shows it fullscreen. In extend mode the system gains a real virtual display, so windows and the mouse can move straight onto it.

**Website: [mivara.link](https://mivara.link)** · [download mirror](https://mivara.link/#download) · [comparisons and guides](https://mivara.link/guide/old-laptop-second-screen/)

[![Version](https://img.shields.io/badge/version-0.13.0-blue)](https://github.com/wzy-777/Mivara)
[![Download Latest Installer](https://img.shields.io/badge/download-latest%20installer-brightgreen?logo=github&logoColor=white)](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-Setup.exe)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)](#requirements)
[![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20macOS-lightgrey)](#requirements)
[![License: MIT / GPL-3.0](https://img.shields.io/badge/License-MIT%20%2F%20GPL--3.0-yellow.svg)](#license)

| Casting in practice (extend / mirror) | Device discovery |
|:---:|:---:|
| ![Home session card with live statistics during a cast](docs/assets/streaming.png) | ![Automatic LAN device discovery](docs/assets/device-list.png) |

## Highlights

- **Extended desktop** — a real virtual display; windows and the pointer move straight onto it, positions are remembered, and every exit path cleans it up.
- **Stitching (software KVM)** — one keyboard and mouse for two PCs (Windows / Linux-X11), switchable sides, no picture sent.
- **File drop and transfer** — during a stitch session, drag files across the screen edge to copy them to the peer (Windows / Linux-X11, copy-only); or browse both machines side by side with a queue and SHA-256 verification. Both are on by default.
- **Clipboard sync** — once a cast, extend or stitch session is established, **text, images and regular files** copied on PC A can be pasted on PC B, and vice versa; admitted only from the current session's peer, on by default and switchable under Receiving & Security (files are copied eagerly into the peer's temp folder, directories skipped, size-capped).
- **Zero-config discovery** — SSDP finds peers automatically; direct IP works when multicast is blocked.
- **High quality, low latency** — H.264 / H.265 / AV1, hardware encoding first, up to 120 FPS, live reconfiguration.
- **Connection authorization** — allow any connection (the new-install default), password only, or manual approval (recommended); casting, extending, stitching and file transfer share one policy.
- **Ready out of the box** — launch at logon (Windows) and auto-receive are on by default; on Windows, closing hides to the tray without interrupting a session; in-app updates.
- **Cross-platform** — Windows 10/11, Linux (X11), macOS 10.15+; extend mode needs a Windows sender.

## How it compares with Spacedesk and Deskreen

- **vs Spacedesk** — Spacedesk receivers cover Windows, Android, iOS and browsers, which suits phones, tablets and temporary devices; Mivara installs a native client on both ends and targets a second computer, with an extended desktop, shared keyboard/mouse and file transfer designed for a two-machine workflow. [Full comparison](https://mivara.link/vs/spacedesk/)
- **vs Deskreen** — Deskreen streams to any browser, so the receiver installs nothing; Mivara installs a client on both ends for lower latency, an interactive extended desktop and shared input. [Full comparison](https://mivara.link/vs/deskreen/)
- **Turning an old laptop into a second screen** — [step-by-step guide](https://mivara.link/guide/old-laptop-second-screen/).

## Quick Start

### Windows (recommended)

1. Download [Mivara-Setup.exe](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-Setup.exe) (or pick a version from [Releases](https://github.com/wzy-777/Mivara/releases)). If GitHub is slow, use the website mirror: [mivara.link/#download](https://mivara.link/#download).
2. Run the installer. It is not code-signed, so SmartScreen may prompt — see [below](#windows-smartscreen-notice).
3. Open Mivara on the receiver. A new install already has receiving and "Allow any connection" enabled, so a sender on the same LAN can connect without an approval prompt; on a network you do not fully trust, switch to "Password only" or "Manual approval" under Settings → Receiving & Security first. On the sender click "Connect device", pick a device, then choose "Cast", "Extend" or "Stitch" (both stitch roles work on Windows or Linux/X11 — see the [User Guide](docs/en/usage.md#stitch-software-kvm)).

> Extend mode requires the virtual display driver to be installed once — see [Virtual Display Driver](docs/en/virtual-display.md).

### Linux

1. Download [Mivara-linux-x86_64.tar.gz](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-linux-x86_64.tar.gz) (portable) or [Mivara-linux-amd64.deb](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-linux-amd64.deb) (Ubuntu 22.04); ARM64 devices use [Mivara-linux-aarch64.tar.gz](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-linux-aarch64.tar.gz) (portable) or [Mivara-linux-arm64.deb](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-linux-arm64.deb) (Ubuntu 22.04).
2. Install one of (deb or portable):
   - Ubuntu: `sudo apt install ./Mivara-linux-amd64.deb`
   - Ubuntu (ARM64): `sudo apt install ./Mivara-linux-arm64.deb`
   - Other distros: extract the matching architecture's tarball, enter the directory and run `./install.sh` (defaults to `~/.local`; `sudo ./install.sh` uses `/usr/local`)
3. Launch "Mivara" from the application menu or run `mivara`. Linux supports mirroring, receiving, file transfer and both stitch roles (X11 session); extend needs a Windows sender.

> The portable bundle ships the FFmpeg/SDL/libcurl runtime and needs glibc 2.35+ with an X11 desktop; the `.deb` is built against Ubuntu 22.04's FFmpeg ABI. Clipboard sync on Linux additionally needs `xclip` (X11) or `wl-clipboard` (Wayland): the `.deb` installs xclip automatically; portable-bundle users must install one. See [Building & Packaging](docs/en/building.md#prebuilt-linux-packages).

### Build from source

```bash
git clone https://github.com/wzy-777/Mivara.git
cd Mivara
make install-deps    # install system dependencies
make                 # build bin/app, bin/sender, bin/receiver
./bin/app            # launch the GUI
```

Other platforms and packaging: [Building & Packaging](docs/en/building.md).

## Requirements

| Platform | Version | Dependencies |
|----------|---------|--------------|
| Windows | Windows 10 1903+ / Windows 11 | Installer bundles the runtime DLLs; building from source needs MinGW-w64 (MSYS2), MSVC is not supported |
| Linux | Ubuntu 18.04+ / Debian 10+ / Fedora 32+ / Arch | X11, GCC 8+, libX11, SDL2, SDL2_ttf, any system CJK font |
| macOS | Catalina 10.15+ | Clang 12+, SDL2, SDL2_ttf (`brew install sdl2 sdl2_ttf`) |

- `sender` / `app` embed a `requireAdministrator` manifest and need one UAC confirmation at launch; `receiver` does not run elevated.
- Extend mode relies on a Windows indirect display driver, installed once — see [Virtual Display Driver](docs/en/virtual-display.md).
- Linux prebuilt packages: the portable `.tar.gz` needs glibc 2.35+ (X11 desktop); the `.deb` targets Ubuntu 22.04. Build from source on older distros.

## Documentation

| Document | Contents |
|----------|----------|
| [Website](https://mivara.link) | Product overview, download mirror, comparisons and guides |
| [User Guide](docs/en/usage.md) | Display modes, GUI flow, shortcuts, settings and history |
| [Architecture & Protocol](docs/en/architecture.md) | Directory layout, data flow, protocol v3 and connection authorization, codecs and sidecar services |
| [Building & Packaging](docs/en/building.md) | Requirements, dependencies, build targets, Windows and Linux packages |
| [Virtual Display Driver](docs/en/virtual-display.md) | MttVDD installation and resolution configuration |
| [Network & Firewall](docs/en/network.md) | Ports, firewall rules, network requirements |
| [Performance](docs/en/performance.md) | Bandwidth, latency and statistics |
| [Troubleshooting](docs/en/troubleshooting.md) | Common issues, SmartScreen notice, diagnostic commands |
| [Roadmap](docs/en/roadmap.md) | Shipped and planned features |

中文文档：[docs/zh](docs/zh/) · [README.md](README.md)

## Windows SmartScreen Notice

The installer is currently not code-signed, so the first download or launch may show "isn't commonly downloaded", "Windows protected your PC" or "Publisher: Unknown" — these are SmartScreen reputation prompts, not malware verdicts. Verify the SHA-256 first (see the release notes and `SHA256SUMS.txt`):

```powershell
Get-FileHash "$HOME\Downloads\Mivara-Setup.exe" -Algorithm SHA256
```

If it matches: browser download bar → "…" → "Keep"; then double-click the installer → "More info" → "Run anyway". Full details: [Troubleshooting · SmartScreen](docs/en/troubleshooting.md#windows-smartscreen-notice).

## Security

Mivara is designed for **trusted LANs**. The receiver can require manual approval, a password, or allow any connection; **a new install — and an upgrade whose config.ini lacks these keys — defaults to allowing any connection and starts receiving automatically**. 8081 (video and authorization), 8084 (stitch keyboard/mouse) and 8086 (two-way file transfer, on by default) obey the same policy, 8085 (stitch file drop, on by default) and 8087 (reverse drop listener, enabled with it) are gated by a one-shot token from the active stitch session, 8088 (clipboard sync, on by default) admits only the current authorized session's peer address, and 8082 (compute offload) and 8083 (port inspector) only accept the token of the current authorized session. Still note:

- **Authorization is not encryption.** The password is only an admission check (a PBKDF2 record is stored locally, the password never crosses the wire and is verified with an HMAC challenge); **the video stream, stitch events, clipboard content and file contents are not encrypted**, so other devices on the link can still capture them.
- The default "Allow any connection" policy admits any device that can reach the ports and hands it the session token, so 8082 (compute offload) and 8083 (port inspector, which can terminate processes) become reachable too; file transfer, file drop and clipboard sync are on by default as well. Use that default only on a network you fully control; otherwise switch to password-only or manual approval.
- Never port-forward these ports to the public internet. See [SECURITY.md](SECURITY.md) for the threat model and how to report a vulnerability.

## Acknowledgements

The virtual display driver comes from **[VirtualDrivers/Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)**.

Third-party components and their licenses are listed in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## License

The **source code** is released under the [MIT License](LICENSE) © 2026 wzy-777. The released `sender` / `receiver` binaries link GPL-licensed FFmpeg (GPL-3.0-or-later on Windows; the distribution's GPL-2.0-or-later build on Linux), so **those two binaries are distributed under GPL-3.0-or-later** (full text: [LICENSES/GPL-3.0-or-later](LICENSES/GPL-3.0-or-later)); `app` does not link FFmpeg. See [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for the component list and how to obtain FFmpeg's corresponding source.

---

<div align="center">

**Linux • Windows 10/11 • macOS — one codebase, every platform.**

</div>
