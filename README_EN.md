# Mivara

[中文](README.md) | English

**Zero-config LAN casting · Wireless second monitor**

*For you who work across two computers and two screens.*

Turn any computer on your LAN into a second screen. The sender captures and streams its display; the receiver shows it fullscreen. In extend mode the system gains a real virtual display, so windows and the mouse can move straight onto it.

**Website: [mivara.link](https://mivara.link)** · [download mirror](https://mivara.link/#download) · [comparisons and guides](https://mivara.link/guide/old-laptop-second-screen/)

Mivara is free and open-source software, licensed under **AGPL-3.0-or-later**; the source code is at the [GitHub repository](https://github.com/wzy-777/Mivara).

[![Version](https://img.shields.io/badge/version-1.0.0-blue)](https://github.com/wzy-777/Mivara-Releases)
[![Download Latest Installer](https://img.shields.io/badge/download-latest%20installer-brightgreen?logo=github&logoColor=white)](https://github.com/wzy-777/Mivara-Releases/releases/latest/download/Mivara-Setup.exe)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)](#requirements)
[![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux-lightgrey)](#requirements)
[![License: AGPL-3.0-or-later](https://img.shields.io/badge/License-AGPL--3.0--or--later-blue.svg)](#license)
[![Source](https://img.shields.io/badge/source-GitHub-black?logo=github&logoColor=white)](https://github.com/wzy-777/Mivara)

| Casting in practice (extend / mirror) | Device discovery |
|:---:|:---:|
| ![Home session card with live statistics during a cast](docs/assets/streaming.png) | ![Automatic LAN device discovery](docs/assets/device-list.png) |

## Highlights

- **Extended desktop** — a real virtual display; windows and the pointer move straight onto it, positions are remembered, and every exit path cleans it up.
- **Stitching (software KVM)** — one keyboard and mouse for two PCs (Windows / Linux-X11), switchable sides, no picture sent.
- **File drop and transfer** — during a stitch session, drag files across the screen edge to copy them to the peer (Windows / Linux-X11, copy-only); or browse both machines side by side with a queue and SHA-256 verification. Both are on by default.
- **Clipboard sync** — once a cast, extend or stitch session is established, **text, images and regular files** copied on PC A can be pasted on PC B, and vice versa; admitted only from the current session's peer, on by default and switchable under Settings → Files & Clipboard (files are copied eagerly into the peer's temp folder, directories skipped, size-capped).
- **Zero-config discovery** — SSDP finds peers automatically; direct IP works when multicast is blocked.
- **High quality, low latency** — H.264 / H.265 / AV1, hardware encoding first, up to 120 FPS, live reconfiguration.
- **Connection authorization** — allow any connection (the new-install default), password only, or manual approval (recommended); casting, extending, stitching and file transfer share one policy.
- **Ready out of the box** — launch at logon (Windows) and auto-receive are on by default; on Windows, closing hides to the tray without interrupting a session; in-app updates.
- **Cross-platform** — Windows 10/11, Linux (X11); extend mode needs a Windows sender.

## How it compares with Spacedesk and Deskreen

- **vs Spacedesk** — Spacedesk receivers cover Windows, Android, iOS and browsers, which suits phones, tablets and temporary devices; Mivara installs a native client on both ends and targets a second computer, with an extended desktop, shared keyboard/mouse and file transfer designed for a two-machine workflow. [Full comparison](https://mivara.link/vs/spacedesk/)
- **vs Deskreen** — Deskreen streams to any browser, so the receiver installs nothing; Mivara installs a client on both ends for lower latency, an interactive extended desktop and shared input. [Full comparison](https://mivara.link/vs/deskreen/)
- **Turning an old laptop into a second screen** — [step-by-step guide](https://mivara.link/guide/old-laptop-second-screen/).

## Quick Start

### Windows (recommended)

1. Download [Mivara-Setup.exe](https://github.com/wzy-777/Mivara-Releases/releases/latest/download/Mivara-Setup.exe) (or pick a version from [Releases](https://github.com/wzy-777/Mivara-Releases/releases)). If GitHub is slow in mainland China, use the [Gitee mirror](https://gitee.com/Zhiyuan_WZY/Mivara-Releases/releases) or the website mirror: [mivara.link/#download](https://mivara.link/#download). The in-app updater automatically falls back to Gitee / the website mirror when GitHub is unreachable.
2. Run the installer. It is not code-signed, so SmartScreen may prompt — see [below](#windows-smartscreen-notice).
3. Open Mivara on the receiver. A new install already has receiving and "Allow any connection" enabled, so a sender on the same LAN can connect without an approval prompt; on a network you do not fully trust, switch to "Password only" or "Manual approval" under Settings → Receiving & Security first. On the sender click "Connect device", pick a device, then choose "Cast", "Extend" or "Stitch" (both stitch roles work on Windows or Linux/X11 — see the [User Guide](docs/en/usage.md#stitch-software-kvm)).

> Extend mode requires the virtual display driver to be installed once — see [Virtual Display Driver](docs/en/virtual-display.md).

### Linux

1. Download [Mivara-linux-x86_64.tar.gz](https://github.com/wzy-777/Mivara-Releases/releases/latest/download/Mivara-linux-x86_64.tar.gz) (portable) or [Mivara-linux-amd64.deb](https://github.com/wzy-777/Mivara-Releases/releases/latest/download/Mivara-linux-amd64.deb) (Ubuntu 22.04); ARM64 devices use [Mivara-linux-aarch64.tar.gz](https://github.com/wzy-777/Mivara-Releases/releases/latest/download/Mivara-linux-aarch64.tar.gz) (portable) or [Mivara-linux-arm64.deb](https://github.com/wzy-777/Mivara-Releases/releases/latest/download/Mivara-linux-arm64.deb) (Ubuntu 22.04).
2. Install one of (deb or portable):
   - Ubuntu: `sudo apt install ./Mivara-linux-amd64.deb`
   - Ubuntu (ARM64): `sudo apt install ./Mivara-linux-arm64.deb`
   - Other distros: extract the matching architecture's tarball, enter the directory and run `./install.sh` (defaults to `~/.local`; `sudo ./install.sh` uses `/usr/local`)
3. Launch "Mivara" from the application menu or run `mivara`. Linux supports mirroring, receiving, file transfer and both stitch roles (X11 session); extend needs a Windows sender.

> The portable bundle ships the LGPL FFmpeg/SDL/libcurl runtime and needs glibc 2.35+ with an X11 desktop; the `.deb` bundles the same private runtime libraries and targets Ubuntu 22.04. Clipboard sync on Linux additionally needs `xclip` (X11) or `wl-clipboard` (Wayland): the `.deb` installs xclip automatically; portable-bundle users must install one. See [Installation & Requirements](docs/en/building.md#prebuilt-linux-packages).

## Requirements

| Platform | Version | Dependencies |
|----------|---------|--------------|
| Windows | Windows 10 1903+ / Windows 11 (x64) | Installer bundles the runtime DLLs (including LGPL FFmpeg) |
| Linux | Ubuntu 22.04 / other glibc 2.35+ X11 desktops | Prebuilt packages bundle the runtime libraries; the `.deb` targets Ubuntu 22.04, other distros use the portable `.tar.gz` |

- `sender` / `app` embed a `requireAdministrator` manifest and need one UAC confirmation at launch; `receiver` does not run elevated.
- Extend mode relies on a Windows indirect display driver, installed once — see [Virtual Display Driver](docs/en/virtual-display.md).
- Mivara is open-source under AGPL-3.0-or-later; the source is at the [GitHub repository](https://github.com/wzy-777/Mivara), and see [Building from source](docs/en/building.md#building-from-source) for build steps. There is no official macOS release yet.

## Documentation

| Document | Contents |
|----------|----------|
| [Website](https://mivara.link) | Product overview, download mirror, comparisons and guides |
| [User Guide](docs/en/usage.md) | Display modes, GUI flow, shortcuts, settings and history |
| [Architecture & Protocol](docs/en/architecture.md) | Module layout, data flow, protocol v4 and connection authorization, codecs and sidecar services |
| [Installation & Requirements](docs/en/building.md) | Requirements, Windows and Linux packages, updates and verification |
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

Mivara is designed for **trusted LANs**. The receiver can require manual approval, a password, or allow any connection; **a new install — and an upgrade whose config.ini lacks these keys — defaults to allowing any connection and starts receiving automatically**. 17081 (video and authorization), 17084 (stitch keyboard/mouse) and 17086 (two-way file transfer, on by default) obey the same policy, 17085 (stitch file drop, on by default) and 17087 (reverse drop listener, enabled with it) are gated by a one-shot token from the active stitch session, 17088 (clipboard sync, on by default) admits only the current authorized session's peer address, and 17083 (port inspector) only accepts the token of the current authorized session. Still note:

- **Authorization is not encryption.** The password is only an admission check (a PBKDF2 record is stored locally, the password never crosses the wire and is verified with an HMAC challenge); **the video stream, stitch events, clipboard content and file contents are not encrypted**, so other devices on the link can still capture them.
- The default "Allow any connection" policy admits any device that can reach the ports and hands it the session token, so 17083 (port inspector, which can terminate processes) becomes reachable too; file transfer, file drop and clipboard sync are on by default as well. Use that default only on a network you fully control; otherwise switch to password-only or manual approval.
- Never port-forward these ports to the public internet. See [SECURITY.md](SECURITY.md) for the threat model and how to report a vulnerability.

## Acknowledgements

The virtual display driver comes from **[VirtualDrivers/Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)**.

Third-party components and their licenses are listed in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## License

Mivara is free and open-source software licensed under the **GNU Affero General Public License v3.0 or later (AGPL-3.0-or-later)**; see [LICENSE](LICENSE). The complete source code is at [wzy-777/Mivara](https://github.com/wzy-777/Mivara). The shipped `sender` / `receiver` binaries dynamically link **LGPL-3.0-or-later** FFmpeg shared libraries (a pinned LGPL build without GPL components such as x264/x265). Third-party components and licenses are listed in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) and [LICENSES/](LICENSES/). Historical versions: 0.16.0 was released under a proprietary license, and 0.15.1 and earlier under the MIT License; each remains under the license it was published with.

---

<div align="center">

**Linux • Windows 10/11 • macOS — one codebase, every platform.**

</div>
