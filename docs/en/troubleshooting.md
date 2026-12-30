# Troubleshooting

> [Docs index](../README.md) · [Back to README](../../README_EN.md) · [中文](../zh/troubleshooting.md)

This page lists common problems by symptom and how to fix them. Driver errors are covered in [Windows Virtual Display Driver](virtual-display.md); build and runtime DLL-closure issues in [Building](building.md).

## Common Issues

| Symptom | Cause | Fix |
|---------|-------|-----|
| No receivers found | UDP 11900 multicast and broadcast both blocked | Use direct connect `sender <IP>` |
| Exits instantly / no logs from receiver | `receiver`/`app` use the GUI subsystem (-mwindows), stdout discarded | sender logs to console natively; relink receiver/app with `-mconsole` to see output (see [Building](building.md)) |
| Missing *.dll | Incomplete runtime DLL closure | Run `make copy-dlls` to complete the closure (it resolves imports recursively with `objdump -p`; do not use `ldd`, which silently reports nothing for the `requireAdministrator` sender/app; `SDL3.dll` needed by sdl2-compat is copied automatically); DLLs must sit next to the exe (`bin/`); see [Building](building.md) |
| Connection refused | Receiver not running | Check port 17081, restart the receiver |
| Clicking a device reports "connection failed" or the log shows TCP probe failed | The app runs a TCP preflight: refused means the peer's receive service is not listening on 17081/17084; a timeout means SYNs are lost or delayed (commonly Wi-Fi power saving or weak signal on the peer) | The preflight retries automatically for about 7.5 s while the UI stays on "connecting" and Stop remains clickable; on refusal check that the peer has receiving enabled. On timeout check both Wi-Fi links; the Linux peer's `app.log` names any wireless interface with power saving enabled — run `sudo iw dev <iface> set power_save off`, and persist it with `nmcli con modify <connection> 802-11-wireless.powersave 2` |
| "Virtual display driver is not installed on the sender" | MttVDD is missing on the sender (older installers only copied files) | Reinstall with the virtual-display task selected, or use [Manual Installation and Repair](virtual-display.md) |
| "MttVDD is installed, but no virtual monitor was exposed" | The device exists but cannot be enabled or exposes no monitor | Check Root\MttVDD in Device Manager and `vdd\install_log.txt`; see [Windows Virtual Display Driver](virtual-display.md) |
| Extend mode black screen / no video | Handshake mismatch between the two ends (mode 0=mirror 1=extend) | Use the same binary version on both ends |
| Virtual display stays in Settings > Display after disconnect | Older builds only did a CCD detach, or sender/app not run as admin | Fixed: the Root\MttVDD device is disabled at exit (sender/app must run elevated). If the log shows a disable failure, manually disable "Virtual Display Driver" in Device Manager. See [Windows Virtual Display Driver](virtual-display.md) |
| "Check for updates" fails (DNS / timeout / secure connection failed / cannot reach the proxy) | The check contacts the GitHub release repository, the Gitee mirror and mivara.link; a flaky direct connection (corporate or mainland-China networks) makes it fail. On Linux/macOS the updater uses libcurl and honours environment variables or `config.ini`'s `update_proxy`; after a previous success found a release, a failed refresh shows "cannot refresh" and keeps that release downloadable; the raw curl diagnostic goes to `app.log` | Put `update_proxy=http://127.0.0.1:7890` in `~/.config/mivara/config.ini` (`direct` = never proxy; empty = follow `https_proxy` etc.) and restart the app; Windows uses the system proxy. Alternatively use "Open download page" in a browser (system proxy/VPN), and quit Mivara in-app before running the new installer so the virtual display is detached cleanly |
| "Update signature verification failed / update manifest missing / manifest rollback" | The signed `latest.json` failed Ed25519 verification, was malformed, or is older than the highest version this machine has already seen. Causes: one mirror not synced, an unfinished key rotation, or a man-in-the-middle. The client fails closed and **never auto-installs** | Use "Open download page" in a browser and check the version/hash on the GitHub release repository, the Gitee mirror and the official site; for a just-published release, wait for all mirrors and press Retry. Do not work around the rollback guard by changing the system clock or `last_seen_update_version` unless you are certain it is a false positive |
| "Download update" reports a missing checksum file | That release has no `SHA256SUMS.txt` / `SHA256SUMS-linux.txt` (in-app install requires a hash anchor, so it is not offered without one) | Use "Open download page" and install manually |
| "Download update" reports no package for this architecture | That release has no fixed-name package for the running architecture (e.g. aarch64) | Use "Open download page" and pick the matching architecture, or wait for that architecture's artifact |
| On Linux, "Install now" quits the app but it does not relaunch | The privileged install was cancelled (pkexec prompt), apt was locked, or distro dependencies are unmet | Check `~/.cache/mivara/updates/install.log`; for the `.deb` run `sudo apt install ~/.cache/mivara/updates/Mivara-linux-*.deb`, for the portable bundle extract it and run `./install.sh` |
| SmartScreen prompts on download/run ("isn't commonly downloaded" / "Unknown publisher") | Installer is not code-signed and the new file has no download reputation (a normal reputation prompt, not a malware verdict) | Verify the SHA-256, then continue per the prompt — see [Windows SmartScreen Notice](#windows-smartscreen-notice) |
| Stitch occasionally disconnects by itself / the home stitch card says "connection lost, reconnecting…" | A local NIC switch (USB NIC selective suspend, Wi-Fi taking over) or a peer restart invalidated the TCP 17084 socket; it is not a heartbeat false positive | The controller reconnects automatically (1/2/4/8/16/30 s backoff) and Stop stays available; check `[kvm] connection lost: <reason>` and `STAT|event=stitch|state=reconnecting|reason=…` in the log for the cause. For a USB Ethernet adapter, disable "Selective suspend" or raise its idle timeout in Device Manager / adapter advanced properties, and turn off unneeded Wi-Fi auto-connect. With manual/password receive policy the reconnect asks for authorization again. If the peer's IP changed, reconnects keep dialing the old address — press Stop stitch to end the reconnect, then search again |
| Dragging a file during stitch does nothing | File drop is off on one/both ends; the send toggle was only changed after the stitch session started and the old session was never reconnected; TCP 17085 is blocked; `bin/stitchcap.exe` is missing or blocked by security software; the release point is not Explorer/the desktop | Enable "Allow the peer to send files" on the receiver and "Drag to the edge to send files" on the sender under Settings → Files & Clipboard and save; changing the send toggle during a session now reconnects stitch automatically with the new setting (the peer consents again), while the receiver toggle applies on save; allow TCP 17085 (reverse drag also needs TCP 17087 on the controller); keep `bin/stitchcap.exe` next to the exes; release over an Explorer window or the desktop — otherwise items go to `Downloads\Mivara` (or `%LOCALAPPDATA%\Mivara\Received`). If it still fails, read the `STAT|event=drop` stages (`ready/capture/release/sending/receiving/done/error`) in the log to find the break; for capture-layer detail set `MIVARA_DROP_TRACE=1` and `MIVARA_STITCHCAP_TRACE=1` in the sender's environment and reconnect, then read `%TEMP%\mivara-dropctl-trace.log` and `%TEMP%\mivara-stitchcap-trace.log` |
| Dragging into the peer immediately bounces back and the copy is cancelled | Any small pullback after crossing used to count as "hand control back", aborting the drag | Fixed: a file drag now needs a deliberate ~24 px pushback to return. Keep moving onto the peer and release to complete the copy; a reverse drag (target → controller) lands on the controller's desktop and returns automatically on release |
| Files reports disabled / cannot connect | The peer has not enabled file transfer or receiving, TCP 17086 is blocked, or the versions differ | On the peer enable "Allow file transfer" under Settings → Files & Clipboard and start receiving; update both ends; allow TCP 17086 when needed; complete the normal password/manual authorization |
| File transfer upload/download reports "invalid path" or "name or size exceeds the limit" | The peer name contains characters the local OS rejects (on Windows `: * ? " < > \|`, reserved names, trailing dot/space) or exceeds the local component limit | Rename it on the peer and retry; collision suffixes are auto-truncated, but an illegal or over-long original name cannot be created locally |

## Windows SmartScreen Notice

Installing straight from GitHub may show the following prompts on some Windows 10/11 machines — these are **SmartScreen reputation prompts (unsigned file, newly released, low download count), not malware verdicts**:

| Prompt | Where | Cause |
|--------|-------|-------|
| "Mivara-Setup.exe isn't commonly downloaded. Make sure you trust…" | Browser download bar | The file has no download reputation yet (standard Microsoft Defender SmartScreen check) |
| "Windows protected your PC" | On launch (may appear) | The installer is not code-signed |
| "Publisher: Unknown" | UAC elevation prompt | Same (unsigned) |

Verify the file first (must match the SHA-256 in the corresponding release notes):

```powershell
Get-FileHash "$HOME\Downloads\Mivara-Setup.exe" -Algorithm SHA256
```

If it matches, continue per the normal flow:

1. Browser download bar → "…" → "Keep";
2. Double-click the installer → "More info" → "Run anyway".

> If in doubt: Properties → General → "Unblock" (or PowerShell `Unblock-File`) is Windows' official "I trust this file" action — run it after the hash check.

(The installer is currently not code-signed — common for unsigned software.)

## Diagnostic Commands

```bash
netstat -tulpn | grep -E '17081|17083|11900'        # receiver's core ports
nc -zv <receiver-IP> 17081                          # TCP reachability
make check                                          # environment self-check
```
