# Network & Firewall

> [Docs index](../README.md) · [Back to README](../../README_EN.md) · [中文](../zh/network.md)

This page covers the ports Mivara uses on the LAN, the firewall rules the receiver needs, and link-level requirements. For the full port definitions and what each service speaks, see [Architecture & Protocol · Network Ports](architecture.md#network-ports); this page does not repeat the port table.

> **Trusted LAN only.** The receiver defaults to **allow any connection** (on a new install, or when `auth_mode` is missing from `config.ini`; an unknown/corrupt value falls back to manual approval), and 8082/8083 only accept the current session token — but **no channel is encrypted**, and authorization only decides who may connect. Under the default configuration, any device on the same LAN that can reach 8081/8084/8086/8085/8087 is admitted: it can mirror the screen, inject keyboard/mouse input, browse/upload/download files and, during stitch, write files, while neither video, clipboard text nor file content is encrypted (8088 admits only the live session's peer). Because the open policy admits peers without authentication and hands them the session token, 8082 (compute offload) and 8083 (port inspector, which can terminate processes) are reachable by that device too. On untrusted networks use "password only" or "manual approval". Never expose UDP 1900 or TCP 8081–8088 to the internet, and do not port-forward them. See [SECURITY.md](../../SECURITY.md) for the full threat model.

## Firewall Rules (Receiver)

The receiver must accept discovery requests and the video stream from the sender. Windows may show a firewall prompt on first run; if it was denied, or you use a custom firewall/security group, allow the ports manually with the commands below. Ports 1900, 8081–8086 and 8088 below are receiver rules; 8087 is the stitch controller's reverse listener, not a receiver port, so only allow it on a machine acting as the stitch controller that needs to receive files sent back by the target.

```powershell
# Windows (Administrator PowerShell)
New-NetFirewallRule -DisplayName "Mivara SSDP"    -Direction Inbound -Protocol UDP -LocalPort 1900 -Action Allow
New-NetFirewallRule -DisplayName "Mivara Stream"  -Direction Inbound -Protocol TCP -LocalPort 8081 -Action Allow
New-NetFirewallRule -DisplayName "Mivara Compute" -Direction Inbound -Protocol TCP -LocalPort 8082 -Action Allow
New-NetFirewallRule -DisplayName "Mivara Ports"   -Direction Inbound -Protocol TCP -LocalPort 8083 -Action Allow
New-NetFirewallRule -DisplayName "Mivara Stitch"  -Direction Inbound -Protocol TCP -LocalPort 8084 -Action Allow
# Stitch file drop (on by default, can be turned off):
New-NetFirewallRule -DisplayName "Mivara FileDrop" -Direction Inbound -Protocol TCP -LocalPort 8085 -Action Allow
# Two-way file transfer (on by default, can be turned off):
New-NetFirewallRule -DisplayName "Mivara FileTransfer" -Direction Inbound -Protocol TCP -LocalPort 8086 -Action Allow
# Controller side (reverse drop): only needed on a machine acting as the stitch controller:
New-NetFirewallRule -DisplayName "Mivara FileDrop Reverse" -Direction Inbound -Protocol TCP -LocalPort 8087 -Action Allow
# Clipboard sync (on by default, can be turned off; admits only the live session's peer):
New-NetFirewallRule -DisplayName "Mivara Clipboard" -Direction Inbound -Protocol TCP -LocalPort 8088 -Action Allow
```

```bash
# Linux (UFW)
sudo ufw allow 1900/udp comment 'Mivara SSDP'
sudo ufw allow 8081/tcp comment 'Mivara Video Stream'
sudo ufw allow 8082/tcp comment 'Mivara Compute Offload'
sudo ufw allow 8083/tcp comment 'Mivara Port Inspector'
sudo ufw allow 8084/tcp comment 'Mivara Stitch KVM'
sudo ufw allow 8085/tcp comment 'Mivara Stitch File Drop'
sudo ufw allow 8086/tcp comment 'Mivara Two-way File Transfer'
# Controller side (reverse drop), only needed on the controller:
sudo ufw allow 8087/tcp comment 'Mivara Stitch File Drop Reverse (controller side)'
sudo ufw allow 8088/tcp comment 'Mivara Clipboard Sync'
```

## Authorization and Sidecar Security Notice

- **8081 / 8084** obey the same policy from Settings → Receiving & Security: allow any connection / password only / manual approval. New installs default to **allow any connection** (also when `auth_mode` is missing from `config.ini`; an unknown or corrupt value falls back to manual approval). They share one active-session slot: while either has a session, the other is answered "busy". Only a PBKDF2 record is stored locally and the password never crosses the wire (a fresh nonce is answered with a proof domain-separated per port), but **the video and input events are not encrypted**.
- **8082 / 8083** require the 32-byte token of the current authorized 8081 session. It is presented on connect and **re-checked before every request**; the gate is cleared when the session ends, so an already-open sidecar connection loses access on its next request and a new connection with the old token is refused. They are still unencrypted, so a device sniffing the link can read query results or kill requests.
- **8085** is the companion file-drop channel for stitch (optional, on by default on both ends; either end can turn it off): the receiver generates a one-shot 32-byte token for the current stitch session and hands it over after 8084 authorization; 8085 accepts a connection only with that token, and the token dies with the session. **8087** is the reverse (target → controller) listener of the same channel: the controller advertises it in its hello and the target sends to the controller's 8087. It cannot reuse 8085 because the controller usually also runs `receiver.exe` (which owns 8085); the old design then failed to bind and every reverse transfer was refused as an authorization error. It does not claim the 8081/8084 active-session slot and does not add a second approval prompt — but it is unencrypted, so **a device that can sniff 8084 can capture the token and race it to write files over 8085**. It is on by default, so use it only on trusted networks and treat the receive folder as writable by that session.
- **8086** is independent two-way file transfer (optional, on by default; it can be turned off): it follows the same receive policy as 8081/8084 with a separate proof purpose and single-client slot, and does not occupy the video/stitch session. Authorization permits directory browsing, upload/download (multi-select with a queue) and creating one folder in the current directory; the switch is re-checked before every request. Protocol v2 adds entry hidden/mtime metadata, a post-admission device-name frame and MKDIR, so **both ends must be upgraded together**; an older peer gets a version error. The client dials only the numeric IP recorded in Recent connections, never resolves hostnames, and the service listens on IPv4 only. Paths and contents are plaintext and visible to a device sniffing the link, so turn it off on untrusted networks and keep it on only for a fully trusted peer.
- **8088** is clipboard sync (optional, on by default; it can be turned off): text, images and regular files. It has no separate authentication: it admits only the **source address of the currently authorized 8081 cast/extend or 8084 stitch session** and closes as soon as that session ends, so the new port does not widen admission. The link is still plaintext — a device sniffing 8088 can read the synchronized text, images and file contents. Text is never persisted; files are pushed eagerly by the sender and written by the receiver into a private temp folder under `%LOCALAPPDATA%\Mivara\Clipboard` (Linux `$XDG_CACHE_HOME/mivara/clipboard`), SHA-256 verified per file, directories skipped, at most 64 items / 256 MiB per file / 256 MiB total. Turn off "Sync clipboard while connected" on untrusted networks; Linux needs xclip/xsel (X11) or wl-clipboard (Wayland) — the `.deb` declares `xclip | wl-clipboard` and installs it automatically, portable-bundle users must install it themselves, and a missing tool disables the feature with a warning in the log (restart Mivara after installing it); macOS syncs text only.
- "Allow any connection" is the new-install default: it admits any reachable device, which can mirror the screen, inject keyboard/mouse input, browse/upload/download files and write files during stitch. Use it only on a network you fully trust; otherwise choose "password only" or "manual approval".
- Keep the ports on a trusted LAN only — never expose them to the internet or forward them through a router.

## Network Requirements

- All devices on the same subnet
- Multicast depends on switch IGMP snooping; **if multicast is blocked, use direct connect** (`sender <IP>`)
- 1080p@60 over gigabit wired recommended; 5 GHz WiFi works at lower resolutions
