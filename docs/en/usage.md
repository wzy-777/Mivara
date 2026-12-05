# User Guide

> [Docs index](../README.md) · [Back to README](../../README_EN.md) · [中文](../zh/usage.md)

Mivara is a lightweight, cross-platform **screen extension / casting** tool. The sender captures the local screen and streams it over the network to the receiver, which displays it fullscreen.

Two display modes are provided, plus a "stitch" mode that sends no picture at all:

1. **Mirror** — the receiver shows the sender's primary screen in full (demos and presentations).
2. **Extend** — the sender **automatically activates a virtual display**, creating a real desktop workspace; windows and the mouse can be dragged into this "invisible screen" and the receiver shows it in real time. The virtual display is detached when the session ends.
3. **Stitch (software KVM)** — both PCs keep their own monitors and **share one keyboard and mouse**: start on the last-used side of this PC (left / right / top / bottom; right on the first run), push the cursor out of that edge to take over the peer, and move back out of the peer's facing edge (or press Ctrl+Alt+Shift+Q) to hand control back. The side can be switched at any time during the session. No capture, no encoder, no virtual display. **Both stitch roles work on Windows or Linux/X11** (native Wayland sessions are not supported).

Extend mode requires a Windows indirect display driver (IddCx); see [Virtual Display Driver](virtual-display.md) for installation. The driver only needs to be installed once — attaching/detaching the virtual display is managed automatically during the session.

This page covers day-to-day use: the interface and capabilities first, then connecting by display mode. For discovery, handshakes and streaming internals, see [Architecture & Protocol](architecture.md).

## Screenshots

The GUI is Chinese-only; the screenshots below show the Home screen (light/dark), device discovery, and an active stream:

| Home (light) | Home (dark) |
|:---:|:---:|
| ![Home (light)](../assets/home-light.png) | ![Home (dark)](../assets/home-dark.png) |

| Device discovery | Streaming |
|:---:|:---:|
| ![Device discovery](../assets/device-list.png) | ![Streaming](../assets/streaming.png) |

## Features

| Category | Capability |
|----------|-----------|
| **Extend mode** | Virtual display auto-enabled and attached at session start; on every exit path (normal end / Ctrl+C / disconnect / console close / hard-kill fallback) it is detached and the device is disabled, so it vanishes from system settings completely |
| **Virtual display integration** | Activation/deactivation/positioning done in-process via the CCD API — no manual display-settings fiddling |
| **Video codecs** | H.264 / H.265 / AV1 (FFmpeg), hardware-first (NVENC/QSV/AMF/VAAPI) with automatic software fallback (libx264/libx265/SVT-AV1); RLE lossless option kept |
| **Live reconfigure** | Change codec/quality/bitrate/fps/scale/chroma mid-session — applied in seconds without dropping the stream (codec switches blip for a frame or two) |
| **Visible cursor** | The pointer is drawn into the video frames; in extend mode this equals "pointer crossing" |
| **Direct connect** | `sender <IP>` skips discovery — works when SSDP multicast is blocked by network policy |
| **Discovery** | Zero-config SSDP (UDP 1900 multicast + broadcast fallback); concurrent NIC listeners, a total deadline and cancellation; the first device appears immediately and later devices are added incrementally |
| **Connection history** | Last 20 sessions that actually started, embedded on Home — one-click direct connect, no search; failed connections add no entry |
| **Stitch (software KVM)** | One keyboard/mouse drives two PCs: a Windows controller uses low-level input hooks + Raw Input and a Linux/X11 controller uses XInput2, forwarding over TCP 8084; a Windows target injects with `SendInput`, a Linux/X11 target with XTest; shares the same receive policy as cast/extend (both roles Windows/Linux-X11) |
| **Stitch file drop (optional)** | Drag to the shared edge and release over a file manager/desktop folder on the peer; copy-only, never moves or deletes the source, collisions are renamed; on by default at both ends. Both directions work on Windows and Linux/X11 |
| **Two-way file transfer (optional)** | Click the folder icon beside a recent computer name to browse local/remote directories with multi-select, a transfer queue, new folder, direct path entry, hidden items and both device names; the page can detach into its own window. TCP 8086, a separate switch on by default, normal connection authorization, SHA-256 verification and no overwriting; collisions get a numeric suffix, over-long stems are truncated to the local component limit, the client dials numeric IPs only, and protocol v2 requires both ends to be the same build |
| **Connection authorization** | Three mutually exclusive policies: allow any connection (the default, risk warning in Settings) / password only (4–8 characters, letters are case-insensitive, never sent over the wire; an over-long entry is reported, never silently truncated) / manual approval for every connection (30 s timeout auto-denies, duplicate requests merge, one prompt at a time); a new install or a missing config.ini key defaults to allow any connection, and only an unknown or corrupt auth_mode value falls back to manual approval |
| **GUI** | SDL2_ttf interface: left nav (Home / Settings), connect-device entry, low-weight receive status bar, connection history, automatic search, device list (cast/extend/stitch), manual IP entry, live session stats on the Home card, independent log window; Settings is split into General / Quality & Codec / Receiving & Security |
| **Close to tray** | On Windows the close button only hides the window and the session keeps running; click the icon to restore and foreground the window, and the right-click menu also lists the live session and recent hosts for a one-click launch, stop or in-place mode switch; launching again wakes the running instance; hiding and quitting never change receive settings |
| **Auto-start / auto-receive** | Launch at logon (on by default, Windows only: Task Scheduler, no UAC prompt; checked and registered at startup, re-applied on Save and verified by reading the task back, and cleared at startup on other platforms where the switch shows off); "Allow other devices to connect" is the live switch (starts/stops immediately, not persisted; it is on at startup when auto-receive is on), while "Start receiving automatically" is the only persisted startup preference (on by default); starting or stopping receive manually never changes it |
| **Update check** | A "Check for updates" button in Settings plus an automatic check at launch (on by default, at most once per 24 h per machine, can be turned off). A new release can be downloaded in-app (size + SHA-256 verified) and installed with one click, or opened on the release page for a manual download. Only the GitHub release source is contacted; no local data is uploaded |
| **Performance** | Up to 120 FPS streaming, 4 MB socket buffers, TCP_NODELAY |
| **CPU offload** | RLE frame compression and color conversion offloaded to the receiver's CPU (TCP 8082, RLE mode only) |
| **Port inspector** | Remotely list/query/kill processes on any port of the receiver (TCP 8083) |
| **Cross-platform** | Linux (X11), Windows 10/11, macOS 10.15+ |

For the protocol and implementation behind each capability, see [Architecture & Protocol](architecture.md).

## Display Modes

| Mode | GUI button / CLI | Behavior |
|------|------------------|----------|
| Mirror | "Cast" / `--mode mirror` (default) | Receiver shows the sender's primary screen borderless fullscreen by default; press F11 to return to a resizable window |
| Extend | "Extend" / `--mode extend` | Sender auto-activates a virtual display; receiver shows it borderless fullscreen as a **real desktop workspace** — windows can be dragged in, the mouse crosses over. It opens above other windows but is not kept always-on-top |
| Stitch | "Stitch" / `--mode stitch` | No picture is sent: both PCs use their own monitors and share one keyboard/mouse (both roles Windows/Linux-X11) |

> Earlier "simulated extend" variants (extend-right/below/left: fullscreen mirror with a blue seam line) were removed — they never created a real desktop workspace. Extend always uses `--mode extend` (protocol mode 1).

Extend mode relies on the Windows virtual display driver, which the installer offers by default; installation and resolution configuration are covered in [Virtual Display Driver](virtual-display.md). Before connecting, the sender probes the receiver's current resolution and matches the virtual display to it. If the driver's mode list lacks that size, it is appended by default (`vdd_mode_write=never` disables this); if writes are disabled or fail, the receiver centres the picture with black bars instead of stretching it. The virtual display starts right of the desktop; a position adjusted in Windows Display settings (side, gap and offset) is restored on the next extend session.

### Stitch (software KVM)

Stitch turns two PCs sitting side by side into one workspace **without duplicating any picture**: machine A's desktop stays on A's monitor and B's on B's monitor — only the keyboard and mouse cross over.

- **Entry point**: click "Stitch" on a device row or in the connection history — it starts directly on the last-used side (left / right / top / bottom; right on the first run), and the side can be switched from the session card at any time; the CLI equivalent is `bin/sender <IP> --mode stitch --stitch-side left|right|top|bottom` (port 8084 — never point it at the video port).
- **Requirements**: both roles work on Windows or **Linux/X11** (native Wayland sessions are not supported). Both ends must run the same Mivara version, and the target must be serving ("Start receiving" in the Home status bar, or run `bin/receiver`). A Linux controller needs X11 (XInput2 + XFixes); a Linux target injects with XTest and needs an X11 display plus the `libXtst` runtime library.
- **Authorization**: stitch uses the same Receiving & Security policy as cast/extend and never adds a second confirmation. With manual approval the dialog shows the device name, IP and "Request: stitch control (keyboard and mouse)"; with a password the sender asks for it first; "allow any connection" connects directly. Manual approval auto-denies after 30 s, and a refusal suppresses prompts from that source for 60 s.
- **Busy**: one stitch controller at a time; another connection is told "the peer is receiving another connection" immediately instead of queueing. Cast/extend and stitch also share one active-session slot, so while either mode has a session the other port answers BUSY immediately.
- **Choosing a side**: the side means **where the peer sits relative to this PC**, and it decides both the local edge the cursor leaves through and the peer's edge it enters from. Right: leave the local right edge, enter at the peer's left edge, return by leaving its left edge. Left: leave the local left edge, enter at the peer's right edge, return through its right edge. Top: leave the local top edge, enter at the peer's bottom edge, return through its bottom edge. Bottom: leave the local bottom edge, enter at the peer's top edge, return through its top edge. `Ctrl+Alt+Shift+Q` always hands control back immediately.
- **Switching mid-session**: a stitch session never leaves **Home** — the home stitch card shows the target, connection state, control state and the four "Direction" choices; a click takes effect immediately. If control is currently on the peer it is handed back first, and the new side becomes the default for the next session. With "Status console" enabled the **sender** has no stdin channel, so a switch restarts the sender and reconnects — the authorization runs again. The receiver is unaffected: it always keeps its GUI control channel.
- **Stopping**: "Stop stitch" on the home card ends the session; closing the receiver window (or ESC/Q) disconnects immediately and releases every held key. Stopping receive mode from the GUI ends the receiver process directly, so a key or mouse button held at that instant may stay down on that PC until tapped once. The controller notices a normal peer exit or crash through its socket read side. With current builds on both ends, a network outage or power loss is detected by a heartbeat every 3 seconds with a 9-second deadline, followed by release of held input. If the drop was only a local NIC switch, Wi-Fi roam or a peer restart, the controller reconnects automatically and the home card shows "reconnecting stitch" with "connection lost, reconnecting…"; Stop stitch remains available throughout. Keys held at the moment of the drop are released by the peer once it detects the loss. If the receiver uses manual approval or a password, an automatic reconnect runs the approval dialog or password prompt again; if nobody answers, the reconnect ends with an authorization timeout and the session must be started again.
- **Permissions**: a receiver launched from the GUI inherits the GUI's administrator token (the GUI needs elevation for extend mode), so stitch input can reach elevated windows; a standalone `bin/receiver` runs unelevated and cannot type into administrator windows. Linux has no UIPI restriction; XTest injection only reaches the current X11 session, and native Wayland windows do not receive it.
- **File drop and drag visuals**: Both directions work on Windows and Linux/X11. Windows peers use Explorer/OLE and the real Explorer drag image; a Linux controller captures local drags with an XDND strip and runs the 8087 reverse listener, while a Linux target delivers forward copies with XDND and captures reverse drags with an XDND strip on its facing edge. A Linux target hands the forward release point to a known XDND file manager under the cursor (matched by window class: Nautilus, Dolphin, Thunar, PCManFM, Nemo, Caja, ... as well as the KDE Plasma/Xfce desktops); terminals, editors and other windows are not treated as drop points. A Linux controller resolves a reverse release point from its own cursor at drop time, with the same rules. When there is no accepting file manager, or a forward controller has never moved the remote cursor on the peer, files go to `~/Downloads/Mivara` (override with `MIVARA_DROP_DIR`). A Linux peer shows a self-drawn card by default; when a Windows source sends the real drag image it is displayed instead (ARGB with a compositor, otherwise composited opaquely).
- **Security**: the stitch channel is unencrypted and intended for a trusted LAN only; authorization decides *who may connect* and does not encrypt the input events. Either side can hand control back at any time. With the default configuration ("allow any connection", plus file drop and file transfer on by default), any device on the same LAN that can reach 8081/8084/8086/8085/8087 is admitted: it can mirror the screen, inject keyboard/mouse input, browse/upload/download files and, during stitch, write files to this PC; because open admits peers without authentication and hands them the session token, 8082 (compute offload) and 8083 (port inspector, which can terminate processes) are reachable too; neither the picture nor file contents are encrypted. On untrusted networks, switch to "password only" or "manual approval".
- **File drop (optional, copy-only)**: Settings → General provides "Allow the peer to send files" (receiving side) and "Drag to the edge to send files" (sending side); both are on by default (also when these keys are missing from config.ini). Those defaults come from the GUI reading config.ini; when running the sender CLI directly, --file-drop and --accept-files still default to 0 and must be passed explicitly. If the send toggle changes while a stitch session is running, saving reconnects the session with the new setting (the peer consents again); the receiver toggle takes effect on save. During a stitch session, drag files or folders to the shared edge and they are sent to the peer and **copied** into the folder at the release point: on a Windows target, release over an Explorer window or the desktop (the desktop means the Desktop folder; a subfolder cell is also hit); if the release point is not Explorer/the desktop or cannot be resolved, the items go to `%USERPROFILE%\Downloads\Mivara` (or `%LOCALAPPDATA%\Mivara\Received` when Downloads is not on a local fixed drive or cannot be created) and the log says so. On a Linux/X11 target, the release point is handed to a known XDND file manager under the cursor (matched by window class: Nautilus, Dolphin, Thunar, PCManFM, Nemo, Caja, ... as well as the KDE Plasma/Xfce desktops) and the items enter that window's current folder; terminals, editors and other windows are ignored. When there is no accepting file manager, or the controller has never moved the remote cursor on the peer (the release point is 0,0), they go to `~/Downloads/Mivara` (override with `MIVARA_DROP_DIR`). The source is opened read-only and is **never moved, deleted or overwritten**; name collisions become `name (1).ext`. Only real local files/folders dragged during the session are supported; virtual items such as files inside a zip or an email attachment, and elevated Windows windows, are not. The file channel is unencrypted, so its contents are visible to other devices on the same LAN; use it on trusted networks only.
- **Reverse drag (target → controller)**: on the target's desktop (driven by the controller's mouse and keyboard), drag files or folders to the edge that FACES the controller — Windows peers need about 24 px of extra push; a Linux peer hands control back as soon as the edge is crossed. Control comes back to the controller **carrying the files**, with a drag image next to the cursor (the real Explorer image from a Windows source, a name card from a Linux source); move to the spot you want on the controller's desktop and release. The items are copied there (falling back to the controller's `Downloads\Mivara`, or `~/Downloads/Mivara` on Linux, when that cannot be resolved). Ctrl+Alt+Shift+Q cancels the gesture and hands control back. Both switches are on by default; the target needs "Drag to the edge to send files" and the controller needs "Allow the peer to send files" — with both switches on at both ends, drag copy works in both directions, always copy-only. A Linux target uses an XDND strip on its facing edge; a Linux controller runs the 8087 reverse listener; Windows peers use OLE/stitchcap.
- **Drag feel**: on Windows, after crossing into the peer with a file drag, handing control back requires a deliberate pushback of about 24 px rather than any small pullback, so a natural pullback while aiming does not cancel the copy; a reverse drag completes on release and then returns automatically. On Linux, a forward drag is handled by the shared-edge XDND strip and never enters remote-control state; a reverse drag hands control back as soon as the peer's edge is crossed (no 24 px threshold) and shows the drag card. Ctrl+Alt+Shift+Q always forces control back.
- **Drag image**: when the source provides the Explorer drag image (a Windows controller or target), the peer shows it next to the cursor (icon/thumbnail, file name, shadow and translucency match the source view, with the same cursor offset); a Linux target shows it too, using ARGB with a compositor or an opaque composite otherwise. If the source/peer is an older build, no drag image is provided, or the image transfer is incomplete, it falls back to the self-drawn card: on Windows the item's own system icon or thumbnail plus the file name and "N items"; on Linux the file name/count card, optionally with the `DRAG_ICON` sent by the source. A Linux source (a forward drag from a controller or a reverse drag from a target) does not send a real drag image yet, only the name card. It is display-only and never touches the files.
- **Icon at the release point (Windows)**: after the copy, the receiving side tries to place the new icons at the point where you released over the peer (extra items stack downwards). If that folder or the desktop has "auto arrange icons" enabled, Explorer re-snaps them to its own grid and that arrangement wins. The Linux file manager decides its own icon layout.

### Two-way File Transfer

- **Entry and requirements**: click the folder icon beside a computer name in Home → Recent connections. The peer must run a supporting version, start receiving, and have "Allow file transfer" enabled under Settings → General (it is on by default). No cast or stitch session is required first. The file protocol is v2, so **both ends must run the same build**; an older receiver answers with a version error.
- **Browsing**: the local machine is on the left and the peer on the right; the header shows the local name (本机) and the peer's name (远程, announced after connecting). The toolbar provides back, up, refresh, new folder and a hidden-items toggle; the path box accepts an absolute path (press Enter) and the ▾ button returns to drives/all locations. Click a row to select, double-click a directory to enter it, and use the checkboxes for multi-select (the header checkbox selects every visible row). Columns show name, modification date, type and size. At most the first 1000 entries per directory are listed; symlinks, reparse points, special files, and names that cannot be represented as one cross-platform path component (for example containing `/`, `\` or a control character) are skipped. Remote listings use a platform-independent name rule; names the local OS cannot create (Windows `: ? * " < > |`, reserved names, trailing dot/space, or over-long names) still appear and fail with a local path error only when downloaded.
- **Upload / download**: the "发送 →" button at the top of the left pane copies the checked local files into the right pane's current directory; "← 发送" at the top of the right pane copies the checked remote files into the local current directory. Multiple files can be queued at once; folders are reported and skipped rather than copied recursively. The per-file limit is 64 GiB.
- **Transfer list**: the panel below the panes lists each task's name, state, size, source path and destination path with a 本机/远程 badge. Tasks run one at a time in order. "全部暂停" stops starting further tasks (the active one continues), "全部开始" resumes, "全部取消" cancels queued items and stops the active one, and "清除完结" removes finished/failed/cancelled rows. Each row offers "定位" (jump to the source or destination directory) and "移除/取消".
- **New folder / hidden items**: the "＋" toolbar button creates 新建文件夹 (an automatic numeric suffix when the name exists) in either pane; remote creation follows the same authorization and "Allow file transfer" switch. The "隐" button toggles hidden entries (Windows hidden attribute; POSIX dot prefix). Hidden is a display filter only, not an access control.
- **Integrity and collisions**: data travels in 64 KiB chunks with SHA-256 verification. The receiver writes a temporary file beside the destination and commits only after verification. Existing names are never overwritten; collisions are preserved as `name (1).ext`, and so on. When the stem is too long, it is truncated on a full UTF-8 character boundary to the local filesystem's component limit, keeping the numeric suffix and the extension when possible. Failure or cancellation removes only its own temporary file, and the source remains read-only.
- **Authorization and concurrency**: the peer's allow-any / password / manual policy still applies, with a file-specific proof purpose; manual approval explicitly says browse, upload and download. TCP 8086 has its own single-client slot and can coexist with casting or stitching. Turning off "Allow file transfer" on the peer rejects the next request even on an already-open connection.
- **Detached window**: "分离" moves the page into its own window while the main window stays usable; "合回" in that window returns it. Settings → General → "Detach file-transfer window by default" only affects the next open. Closing the detached window ends the file connection; hiding to the tray hides both windows. Cancelling an upload keeps the connection and the queue alive; cancelling a download needs a reconnect, after which "重新连接" resumes.
- **Cancel and leave**: "取消当前" stops the active item (an upload sends ABORT and reuses the connection; a download closes it), after which "重新连接" starts a fresh one. Back, ESC or entering Settings ends the file connection; hiding to the tray does not interrupt it, and quitting asks before cleaning up the worker.
- **Security**: paths and file contents are plaintext. Authorization is not encryption and does not authenticate the peer's identity. The default policy is "allow any connection" and "Allow file transfer" is on by default, so any device on the same LAN that can reach 8086 can browse, upload, download and create folders directly; on untrusted networks choose "password only" or "manual approval". Use trusted LANs only and never expose 8086 publicly; on Windows, a GUI-launched receiver inherits administrator rights, so enable access only for a peer you trust. Creating a folder is a remote write and belongs to the same trusted-network boundary.

## GUI

Launching the GUI is recommended:

```
bin/app
```

The top-right of the header holds the **appearance switcher** — three icons: sun = Light, moon = Dark, monitor = Follow system. The left side holds the nav bar: **Home** (connect device + receive status bar + connection history) and **Settings** (General / Quality & Codec / Receiving & Security):

- **Appearance**: three icons in the header (sun = Light, moon = Dark, monitor = Follow system); one click recolours the window and writes `theme` to `config.ini`, with no Save needed. For "Follow system", see the platform note in [Settings & History](#settings--history)
- **Home · Connect device**: click "Select target device" to open discovery; searching can be cancelled and results appear incrementally. Each row directly offers "Cast" (mirror the picture), "Extend" (add a desktop) or "Stitch" (share input, no picture) — there is no separate confirm-device-then-choose-mode step. Stitch starts on the last-used direction, which can be switched from the session card
- **Home · Receive status bar**: the low-weight bar below the connect entry shows the receiver's real state — off / starting / waiting for connection / waiting for approval / receiving / failed to start — and its action follows that state (Start receiving / Stop receiving / Retry / Go to Settings). Configuration errors such as a corrupt password record offer "Go to Settings"; click the bar for the local address and receive details
- **Home · Connection history**: only sessions that actually started are recorded — video has started streaming, or a stitch session has been established. Discovery, connection probes, denied authorization and launch failures add no entry. For the last 20 entries, click a row to reconnect with its last mode or choose another mode directly; the folder icon beside the computer name opens two-way file transfer; delete one, clear all, or scroll with the mouse wheel
- **Home · In session**: cast, extend and stitch sessions all run entirely from Home — there is no separate session screen. The home card shows the target, connection state, Log and Stop; cast/extend show codec, FPS, bitrate and resolution live, while stitch shows the four-way "Direction" switch and control state. A failed attempt keeps the same card with the reason plus Log / Retry / Close (Close returns to the connect card so search and manual IP are reachable again). You can switch to Settings without interrupting the session, then use the Home nav item to return to Home. ESC on any other screen only returns Home; **it does not stop the session**
- **Settings · General**: "Startup" contains start receiving automatically (on by default), launch at logon (on by default, Windows only), the stitch file-drop and two-way file-transfer switches, and "Detach file-transfer window by default"; "Updates & diagnostics" contains the status console, log window and automatic update checks; "Update" sits below
- **Settings · Quality & Codec**: the left column has codec (auto/H.264/H.265/AV1/RLE), quality, FPS, bitrate, scale and chroma; the right column has hardware acceleration. **Changed transfer parameters apply live when you save — the stream is not dropped**. The **?** button in the card header opens the bundled [Quality & Codec guide](../help/quality.html) in the browser; the page is currently in Chinese and explains every option with recommended presets
- **Settings · Receiving & Security**: see the next section
- **Settings · Update & Save**: the bottom of General shows the current version and check result; a new release offers "Download update" (with progress) → "Install now" (Windows: after verification the app quits and starts the installer; Linux: after verification the app quits, installs with privilege escalation and relaunches; macOS: opens the release page). You can "Ignore this version". Apart from immediate controls such as appearance and the receive switch, changes are committed with "Save settings". Cancel or ESC goes back, asking first when edits are unsaved; "Restore defaults" changes the working copy and writes only when saved. A failed save keeps the edits and explains the error
- **No devices found**: three options — "Keep searching", "Enter IP manually", "Exit"; a manually entered IP leads to the same three direct mode choices. If a connection fails or no receiver is ever found, see [Troubleshooting](troubleshooting.md)
- **Cast / Extend status**: the home session card keeps the target, current mode and connection phase prominent; waiting for approval is never presented as connected. FPS / bitrate / encoder / resolution are shown directly on the card, with no "Connection details" toggle. Failures retain the target and offer Log / Retry / Close; Stop stays on the card while a session is live
- **ESC**: cancel local edit/choice dialogs, or deny a connection-approval request; Settings asks about unsaved edits before leaving, otherwise goes back; every other non-Home screen returns Home, and Home does nothing. ESC on the file-transfer page also disconnects it; while a path box is being edited the first ESC only leaves the edit, and the same applies in the detached window; otherwise ESC never stops a session managed by the main window; for ESC / Q in the receiver's own video window, see below

## Receiving & Security

"Settings → Receiving & Security" controls the live receive switch and authorization; "Settings → General" contains the two startup preferences.

> **Open by default.** A new install uses "allow any connection": any device on the same LAN that can reach 8081/8084/8086/8085/8087 is admitted, and can mirror the screen, inject keyboard/mouse input, browse/upload/download files and, during stitch, write files to this PC; because the open policy admits peers without authentication and hands them the session token, 8082 (compute offload) and 8083 (port inspector, which can terminate processes) are reachable by that device too. Neither video nor file content is encrypted. On untrusted networks, switch to "password only" or "manual approval".

### Three switches

| Switch | Default | Description |
|--------|---------|-------------|
| Allow other devices to connect to this computer | on (at launch) | **The live receive switch.** At startup it follows the "Start receiving automatically" preference; turning it on starts the receive service, turning it off stops it (neither 8081 nor 8084 listens) and the Home bar changes accordingly. It affects this run only and is **not written to config**: whether the next launch receives is decided solely by "Start receiving automatically" |
| Start receiving automatically | on | **The only persisted startup preference.** On by default: every launch starts receiving regardless of how the previous run ended; when off, a launch does not receive even if it was receiving before exit |
| Auto-start | on (Windows only; shows off on other platforms after launch) | Registers a Windows Task Scheduler job (onlogon, no UAC at logon); on by default, checked and registered at startup, and re-applied on Save with the task read back, the switch reverting to the real state if registration fails. It only launches the app — whether it receives is decided by the row above. Windows only; on other platforms the stored value is cleared at startup and the switch shows off |

Auto-start and the receive switches are independent: starting or stopping receive manually never changes the startup preference, and auto-start never changes whether the app receives.

### The three authorization policies (mutually exclusive)

| Policy | Behavior |
|--------|----------|
| Allow any connection | No password check, no prompt: any device that can reach the port is connected. The settings page shows a risk warning; this is **the default**, and a new install or a missing config.ini key lands here |
| Password only | Requires a 4–8 character connection password (letters are case-insensitive; not empty or all spaces; more than 8 characters is reported as a length error, never silently truncated). Only a PBKDF2 record is stored locally (the plaintext never touches disk or the network); the sender answers a fresh nonce with a proof that is domain-separated per port. The receiver can "Set / Change" the password in Settings (a single field, show/hide), and the sender's field supports paste and show/hide too. Repeated failures share one cooldown across cast, stitch and file transfer |
| Manual approval | Every new connection prompts with the device name, IP and request type; "Allow once" or "Deny", default Deny, auto-denied after 30 s. Repeated requests from the same device while the prompt is open merge into one; only one prompt exists at a time, and another device's request is answered "busy". A second connection while a session is active is answered "busy" immediately instead of queueing. An unknown or corrupt auth_mode value falls back to this policy (fail closed); that fallback covers corrupt values only and does not change the new-install default |

On failure the sender distinguishes **wrong password / denied by the peer / approval timed out / peer busy / network unreachable / incompatible version / receive service not running**, and never shows the password itself.

> **A password is not encryption.** The connection password is only an admission check; the video stream, stitch input events and file contents are **not encrypted**, so other devices on the link can still capture them. The UI never claims that the picture is encrypted.

## Closing to the Tray (Windows)

- Click the window close button: the window hides to the notification area and the **running session continues**; the first hide shows a one-time balloon hint.
- Click the tray icon, or right-click → "Show main window": restores and foregrounds the window (it is also forced up when minimized or behind other apps). If a device asks for approval or the receive service fails while hidden, the window is restored and a balloon appears, so the request is never missed.
- The top of the right-click menu shows the live cast / extend / stitch or receive session (omitted when idle). Hovering that status row opens a submenu with "Show main window" and "Stop cast / Stop extend / Stop stitch / Stop receiving", so a session can be stopped without restoring the window first.
- "Recent connections" lists previously used hosts. Hovering a host opens a submenu whose first line shows the last mode, time and use count, followed by Cast / Extend / Stitch / File transfer. If a sender session is already live, choosing a different mode or host **stops the current session and switches directly**; choosing the current host and mode is a no-op.
- Sessions started from the tray stay hidden while the window is hidden, with balloons for "connecting" or the failure reason; if the peer asks for a password or approval, the window is restored so it can be answered. Switches and stops also confirm with a balloon.
- Right-click → "Quit": ends the app. With a live session it asks first, then fully stops the children, closes connections, releases ports and detaches the virtual display.
- Launching the app again does not create a second instance — it wakes the window that is already running.
- Hiding or quitting never changes startup preferences such as "Start receiving automatically"; the live receive switch affects this run only and is not written to config.

On Windows you can also use the convenience scripts in `scripts/`: `start_receiver.bat` starts the receiver in one click; `启动投屏发送.bat <receiver-IP>` direct-connects and sends.

## Receiver Keys

| Key | Action |
|-----|--------|
| ESC / Q | Disconnect and quit |
| F11 | Toggle fullscreen / window (both mirror and extend modes) |
| Close window | Stop receiving |

## Sender Keys

| Input | Action |
|-------|--------|
| Ctrl+C | Graceful exit (virtual display detached + device disabled) |
| Mode prompt 1/2/3 | Mirror / Extend / Stitch (interactive CLI only) |
| Ctrl+Alt+Shift+Q | Stitch mode: hand the keyboard/mouse back immediately |

## Settings & History

The GUI Settings screen (persisted to `%LOCALAPPDATA%\Mivara\config.ini`):

| Setting | Default | Description |
|---------|---------|-------------|
| Appearance | follow system | Light / Dark / Follow system; the header switcher applies instantly and writes `theme` to `config.ini`, so it needs no Save |
| Codec | H.264 | auto/H.264/H.265/AV1/RLE |
| Hardware accel | on | Prefer GPU encoding |
| Quality / Bitrate | 23 / 0 | Bitrate > 0 uses bitrate mode, otherwise CRF |
| FPS / Scale | 60 / 100% | Sender cap and pre-downscale |
| Chroma | 4:2:0 | 4:4:4 = sharper text (software encode) |
| Status console | off | Shows the classic cmd window for children; the receiver's authorization/status channel is always kept, and its log is also available in the in-app log window |
| Log window | off | Auto-open the independent log window |
| Auto-start | on (Windows only) | Registers a Windows Task Scheduler job (onlogon, no UAC at logon); on by default, checked and registered at startup, and re-applied on Save with the task read back, the switch reverting to the real state if registration fails; cleaned up on uninstall. Windows only; on other platforms it is cleared at startup and shown off |
| Allow other devices to connect | on (at launch) | Live receive switch; at startup it follows "Start receiving automatically", and on/off starts/stops the 8081/8084 listeners immediately and is not written to config |
| Start receiving automatically | on | The only persisted startup preference; on by default, every launch receives, and stopping manually does not change it |
| Allow file transfer | on | Lets an authorized peer browse, upload, download and create folders over 8086; independent of stitch file drop, and disabling it also rejects the next request on an existing connection |
| Detach file-transfer window by default | off | Opens the file-transfer page in its own window next time; the current session can still toggle 分离 / 合回 from the page |
| Authorization policy | allow any connection | Allow any connection / password only / manual approval; a new install or a missing config.ini key defaults to allow any connection, and only an unknown or corrupt value falls back to manual approval |
| Connection password | unset | Password mode only; 4–8 characters (letters are case-insensitive), stored locally as salt + PBKDF2 record, never sent over the wire |
| Auto update check | on | Checks for a new release ~3 s after launch (at most once per 24 h per machine); when off, only the manual button goes online |

A few options exist only in `config.ini`: `extend_res` (`auto` or `WxH`, default `auto`) forces the virtual-display size; `vdd_mode_write` (`always` / `never`, default `always`) controls whether the receiver's resolution may be added to `vdd_settings.xml` (no prompt any more; an old `ask` value is treated as `always`); `stitch_side` (`left` / `right` / `top` / `bottom`, default `right`) stores the last stitch direction, used as the initial side on launch and rewritten whenever it is switched mid-session; and `file_transfer_detach` (`0` / `1`, default `0`) controls whether the next file-transfer page opens in its own window. Security fields are `auto_receive`, `auth_mode`, `auth_salt`, `auth_hash`, `auth_iter` and `tray_hint_shown`; a legacy `allow_receive` key is ignored and no longer written; an unknown or corrupt `auth_mode` is read as `manual` (that fallback alone; the new-install default is still `open`), and `auth_salt`/`auth_hash` are verification records only — the plaintext password is never present.

> "Follow system" reads the OS light/dark preference. Windows reads the `AppsUseLightTheme` registry value and re-checks it every 2 s, so flipping the OS theme is followed immediately; macOS (`AppleInterfaceStyle`) and Linux (GNOME `color-scheme`) are sampled once at startup, so an OS theme change needs a restart of the app there. A failed probe always falls back to light.

**Live reconfigure**: while streaming, change any transfer parameter in Settings and press Save — it takes effect within seconds without dropping the connection (codec/scale switches blip for a frame or two). In classic console mode there is no stdin channel, so the session is restarted with the new parameters instead.

The home session card shows live FPS / bitrate / encoder / resolution directly; its Log button opens the independent log window for child-process output. The cmd console is hidden by default and can be re-enabled in Settings.

The connection-history list (`history.ini`, last 20 sessions that actually started) sits under the connect entry and receive status bar on Home — click to reconnect directly with the last mode (cast/extend/stitch), without searching. While a sender session is live, clicking another host or mode stops the current session and switches directly. Individual entries can be deleted or cleared.
