# Architecture & Protocol

> [Docs index](../README.md) · [Back to README](../../README_EN.md) · [中文](../zh/architecture.md)

This page covers Mivara's directory layout, executables, network ports, the full lifecycle of a session from discovery to teardown, and the protocol v4 and connection-authorization constants and codec options. See [Installation & Requirements](building.md) for installation steps, [User Guide](usage.md) for day-to-day use, and [Troubleshooting](troubleshooting.md) for common issues.

## Directory Layout

```
Mivara/
├── makefile                  # Cross-platform build (Linux/macOS/Windows MinGW)
├── src/                      # Root holds the three executable entries + version; the rest is grouped by module
│   ├── app.cpp               # GUI launcher entry (SDL2 + SDL2_ttf): left sidebar + Home/Settings (history embedded in Home)
│   ├── sender.cpp            # Capture, handshake, streaming entry point
│   ├── receiver.cpp          # Fullscreen render, SSDP broadcast, compute/port services, stitch target entry point
│   ├── version.h             # Single version source (shared by C++ and Inno Setup)
│   ├── core/                 # Shared foundations
│   │   ├── proto.h           # Protocol v4 (handshake + authorization + control packets / codec enum)
│   │   ├── auth.cpp/.h       # SHA-256/HMAC/PBKDF2, password record, session token, failure throttle
│   │   ├── config.cpp/.h     # GUI settings + device-id persistence (config.ini / device.id)
│   │   └── history.cpp/.h    # Connection history (history.ini, grouped by receiver device id)
│   ├── net/                  # Discovery and sidecar network services
│   │   ├── discover.cpp/.h   # SSDP discovery engine
│   │   └── ports.cpp/.h      # Remote port inspection service (17083)
│   ├── capture/              # Capture and virtual display
│   │   ├── capture_dda.cpp/.h # Windows DXGI Desktop Duplication capture
│   │   └── vdd.cpp/.h        # Windows virtual-display lifecycle (MttVDD, shared by sender + GUI)
│   ├── codec/                # Encoding / decoding
│   │   └── codec.cpp/.h      # FFmpeg encode/decode (H.264/H.265/AV1, sender + receiver)
│   ├── kvm/                  # Stitch (software KVM)
│   │   ├── kvm.cpp/.h        # Windows controller (hooks + Raw Input + SendInput)
│   │   ├── kvm_core.cpp/.h   # Stitch core: sockets/time/auth/heartbeat
│   │   ├── kvm_target.cpp/.h # 17084 listener, receive policy and session loop (portable)
│   │   ├── kvm_event_queue.h # Controller event queue
│   │   ├── kvm_x11.cpp       # Linux/X11 target backend (XTest injection)
│   │   ├── kvm_x11_ctl.cpp   # Linux/X11 controller (XInput2 + grabs)
│   │   ├── kvm_ghost_x11.cpp/.h # Linux/X11 drag ghost
│   │   └── kvm_stub.cpp      # Empty backend for other platforms
│   ├── transfer/             # File and clipboard transfer
│   │   ├── drop.cpp/.h       # Stitch edge-drag file channel (17085 / reverse 17087)
│   │   ├── dropshell.cpp/.h  # Windows Shell placement and stitchcap pipes
│   │   ├── stitchcap.cpp     # Edge-drag capture helper (separate bin/stitchcap)
│   │   ├── filexfer.cpp/.h   # Independent two-way file transfer (17086)
│   │   └── clipboard.cpp/.h  # Clipboard sync (17088)
│   ├── update/               # Updates and signing
│   │   ├── update.cpp/.h     # Update check + in-app download/install (GUI only)
│   │   ├── update_manifest.cpp/.h # Update manifest parsing
│   │   ├── update_signature.cpp/.h # Ed25519 verification
│   │   ├── update_pubkey.h   # Compile-time pinned public key
│   │   ├── tweetnacl.c/.h    # Vendored TweetNaCl (public domain)
│   │   ├── tweetnacl_random.cpp # Platform CSPRNG shim (RtlGenRandom / getrandom)
│   │   └── upd_sign.cpp      # Maintainer signer (make sign-tool, never shipped)
│   └── ui/                   # GUI components
│       ├── theme.cpp/.h      # Light/dark themes
│       ├── tray.cpp/.h       # Windows tray icon + single instance (no-ops elsewhere)
│       └── logo_icon.h       # Embedded window icon
├── bin/                      # Executables + runtime DLLs (build output)
├── scripts/                  # Windows convenience launch scripts
├── docs/                     # Chinese/English user docs (index: docs/README.md, screenshots)
├── installer/                # Inno Setup packaging script (Mivara.iss)
├── vdd/                      # Virtual display driver (signed MttVDD + install scripts)
├── winget/                   # winget-pkgs submission manifests (updated per release)
├── test/                     # Local tests / diagnostics (not committed)
└── build/                    # Object files
```

## Executables

| Program | Responsibility |
|---------|----------------|
| `app` | GUI launcher: left sidebar (Home/Settings), connect-device entry, expandable receive details and connection history on Home, SSDP search, device list (cast/extend/stitch/files), manual IP, approval dialogs, two-pane file transfer (optionally its own window, with multi-select, queue, new folder, path entry and hidden items), tray + single instance, live reconfigure |
| `sender` | Captures the screen (GDI/X11/CoreGraphics), negotiates mode, streams; manages virtual-display activation and positioning in extend mode via the vdd module; with `--mode stitch` it runs the stitch controller (kvm module) and never captures |
| `receiver` | SSDP broadcast, fullscreen rendering, hosts the port-inspector, stitch-input and independent file-transfer sidecar services |

## Network Ports

| Port | Protocol | Purpose |
|------|----------|---------|
| 11900 | UDP multicast | SSDP discovery (M-SEARCH / NOTIFY) |
| 17081 | TCP | Video frame stream |
| 17083 | TCP | Remote port inspection service (session token required) |
| 17084 | TCP | Stitch (software KVM) keyboard/mouse input channel (same receive policy as 17081) |
| 17085 | TCP | Stitch file drop (optional, on by default; guarded by a one-shot token from the active stitch session; copy-only) |
| 17086 | TCP | Independent two-way file transfer v2 (optional, on by default; same receive policy with its own proof purpose and client slot; upload/download, folder creation, device-name announcement) |
| 17087 | TCP | Reverse stitch file-drop listener (target → controller; on by default with stitch file drop; uses the controller's session token) |
| 17088 | TCP | Clipboard sync (optional, on by default; admits only the live cast/extend/stitch session's peer address; bidirectional, text / images / regular files, plaintext) |

Every port in the table except 17087 must be allowed on the receiver; 17087 is the controller-side (sender) reverse listener and must be allowed on the controller. See [Network & Firewall](network.md) for firewall rules and network requirements. 17083 is no longer unauthenticated: it only accepts the 32-byte token issued by the current authorized 17081 session, and the token is cleared when the session ends.

New-install defaults (also used when a key is missing from `config.ini`): the connection policy is **allow any connection**; launch at logon (Windows only; cleared at startup on other platforms, where the switch shows off) and "Start receiving automatically" are both on; "Accept files from the peer", "Send files by dragging to the edge", independent file transfer (17086) and "Sync clipboard while connected" (17088) are on too. 17085 follows stitch file drop and is on by default, and 17087 follows it. Because the open policy admits peers without authentication and hands them the session token, 17083 (port inspector, which can terminate processes) is reachable by that device too. With the default configuration, any device on the same LAN that can reach 17081/17084/17086/17085/17087 is therefore admitted: it can mirror the screen, inject keyboard/mouse input, browse/upload/download files and, during stitch, write files; 17088 answers only an authorized session's peer and does not widen admission on its own. **Neither video, clipboard text nor file content is encrypted**. On untrusted networks use "password only" or "manual approval" instead. The only exception is an unknown/corrupt `auth_mode` value, which still falls back to manual approval (fail closed).

## How It Works

A full session runs in order: discovery (or direct connect) → handshake → virtual-display activation in extend mode → frame streaming → teardown. The sections below follow that order.

### 1 — Discovery (SSDP)

```
Receiver  →  joins 239.255.255.250:11900, periodically sends NOTIFY, listens for M-SEARCH
Sender    →  sends M-SEARCH per NIC and listens concurrently; the GUI shows the first reply immediately, then adds later devices
```

- All NIC sockets wait non-blockingly, with three retransmits 100 ms apart. Five seconds is the total scan budget, not a per-NIC/per-packet timeout, and cancellation interrupts the wait.
- Each interface sends multicast, 255.255.255.255 and its own directed broadcast. Replies are deduplicated by **datagram source address + port** before any device is reported; repeated replies no longer cause serial TCP probes, and the actual connection validates reachability.
- The receiver's LOCATION uses the NIC IP on the **same subnet** as the requester.

If network policy blocks even broadcast, use direct connect:

```
bin/sender 192.168.1.105        # skip discovery, connect straight to 17081
bin/sender 192.168.1.105 17081   # or specify the port
bin/sender 192.168.1.105 --mode extend    # non-interactive: set mirror / extend (used by the GUI)
bin/sender 192.168.1.105 --mode stitch    # stitch: only the 17084 input channel, no video (used by the GUI)
```

For more on multicast, subnets and firewalls, see [Network & Firewall](network.md).

### 2 — Extend Handshake

After the receiver and display mode are chosen, **extend mode** first sends an `HsRequestV2` probe with `width = height = 0`: the receiver answers with its current display resolution in `HsResponseV2.recv_width / recv_height` and `status = 3` (bad dimensions), then closes the connection before creating a SDL window or opening a decoder — so nothing flashes on screen. The sender uses this to size the virtual display before starting it. This is a valid request under the existing protocol; the protocol version does not change.

The sender then connects over TCP 17081 and exchanges the real handshake (protocol v4, all fields network byte order):

```
Sender → Receiver   HsRequestV2 (48 bytes, 12 x uint32)
  magic          0x54564853 ('TVHS')
  version        4
  width, height  capture size (downscaling happens inside the encoder)
  fps            target frame rate
  mode           0=mirror  1=extend
  codec          0=raw 1=reserved 2=H.264 3=H.265 4=AV1
  codec_flags    bit0 = sender wants hardware encode
  bitrate_kbps   0 = quality (CRF) mode
  quality        0..51 (CRF-like; 0xFFFFFFFF = encoder-default sentinel, reserved/unused)
  gop_frames     IDR interval (0 = default 2*fps)
  reserved       0

Receiver → Sender   HsAuthStart (64 bytes; sent for every policy)
  magic          0x54564841 ('TVHA')  version 2
  mode           0=any 1=password 2=manual approval
  kdf_iter       PBKDF2 iterations (password mode only)
  salt[16]       password KDF salt (password mode only)
  nonce[32]      fresh for every connection

Sender → Receiver   HsRequestExtV3 (48 bytes)
  magic          0x54564858 ('TVHX')  version 2
  device[32]     sender hostname (shown in the approval dialog)
  flags, reserved

Sender → Receiver   HsAuthProof (40 bytes; password mode only)
  magic 0x54564841  version 2  proof[32]

Receiver → Sender   HsResponseV2 (36 bytes)
  magic, version, recv_width, recv_height
  status         0=OK 1=version 2=codec 3=dims 4=decoder 5=legacy
                 6=busy 7=bad password/throttled 8=approval timeout 9=denied
                 10=receiver authorization record corrupt
  codec          accepted codec
  codec_flags, reserved[2]

Receiver → Sender   HsResponseExtV3 (60 bytes; status=OK only)
  magic 0x54564852 ('TVHR')  version 2  token[32]  flags  device_id[16]
```

`device_id` is a random 16-byte per-install id the receiver keeps in `device.id` in its config directory (all-zero means unavailable), stored separately from `config.ini`. Connection history groups rows by it and updates the stored IP/port on each connection, so a Wi-Fi or DHCP address change does not add a new row. It is not an authentication credential; besides history grouping it also keys per-receiver preferences: the stitch side in `stitch_side.ini` and the extend placement in `extend_pos.ini`. It reads no hardware serial numbers.

Authorization is enforced **on the receiver**: only a local PBKDF2 record exists there, and the proof is purpose-separated:

```
purpose_key = HMAC-SHA256(PBKDF2(fold(password), salt, iter), "Mivara/v1/auth-key" ‖ purpose)
proof       = HMAC-SHA256(purpose_key, "Mivara/v1/auth-proof" ‖ purpose
                          ‖ nonce ‖ HsRequestV2 ‖ HsRequestExtV3)
```

`purpose=1` for 17081, `2` for 17084 and `3` for 17086, so a recorded proof is not interchangeable between ports. `fold` is ASCII-only and locale-independent: `A`–`Z` become `a`–`z`, every other byte is unchanged, so passwords are case-insensitive. Record creation, the 17081 sender and the 17084 stitch controller must all fold before PBKDF2; the receiver only holds the record and never folds it. New passwords use 300,000 PBKDF2 iterations (existing records keep their count). The password itself never crosses the wire. `token` is a random 32-byte per-session token that 17083 must re-check **before every request**. Manual approval is a receiver-side dialog (default deny, 30 s timeout, one prompt at a time; another device is answered "busy"). 17081 and 17084 share one active-session slot: while either has a session, the other answers "busy". Every policy still receives `HsAuthStart` (salt/iter are empty in any/manual mode); a missing or corrupt password record answers `status=10` and is never downgraded to open.

> Purpose separation and the higher iteration count reduce cross-port replay and raw-record reuse, but they do **not** remove offline guessing or the credential-equivalence of a leaked `config.ini` — see [SECURITY.md](../../SECURITY.md).

Both ends must run the same version. A v2 sender (the old 48/36-byte handshake) receives `status=1` **before** the authorization exchange, so an old client cannot bypass the policy. The receiver reads the full 48-byte `HsRequestV2` before checking its magic: only a complete frame whose magic is not `TVHS` triggers the explicit legacy-peer error (no black screen); a peer that sends just the old 16-byte handshake and waits hits the read-timeout/partial-frame path and is not reported as a legacy peer. The sender reads the receiver's first 4-byte magic to tell a `TVHS` response from a `TVHA` challenge.

### 3 — Virtual Display Lifecycle (Extend Mode)

```
Extend mode selected
  → vddStartup():
      save the current non-MTT paths, sources, clone groups and modes
      → enable the Root\MttVDD device (if disabled; SetupAPI, needs admin)
      → the driver reads vdd_settings.xml only at start-up (path from VDDPATH,
        which the install script points at System32\drivers\UMDF when unset);
        if the target size is missing the exact mode is appended by default
        (`vdd_mode_write=never` opts out; backup to .mivara.bak, read-back
        verified) and the device is restarted once when needed; appended
        blocks are marked and the oldest added size is dropped near the IddCx
        mode limit
      → remove automatic MTT clone paths and restore the saved layout
      → select an unused source from actual CCD paths with its own clone group
      → positioned at this receiver's remembered spot (default: right of the
        existing desktop; side / gap / offset are stored per receiver device id,
        with extend.pos as the fallback for one with no record yet), at the
        receiver's resolution when available, otherwise the closest aspect ratio
      → read back the independent topology, actual GDI name and original
        layout before locking the capture source
  → handshake, stream (windows/mouse can cross into the virtual screen)
  → session end / Ctrl+C / peer disconnect / console window closed
  → vddShutdown(): remember the placement for this receiver + detach only MTT paths + DISABLE
    the Root\MttVDD device + restore the original layout → the virtual screen vanishes from
    Settings > Display entirely (not merely detached from the desktop)
```

Implemented in `src/capture/vdd.cpp` / `src/capture/vdd.h` (shared by the sender and the GUI), built on the
Windows CCD API (`QueryDisplayConfig` / `SetDisplayConfig`),
`ChangeDisplaySettingsEx`, and SetupAPI device enable/disable (`DIF_PROPERTYCHANGE`).
Enabling the driver can automatically clone an MTT target onto a physical display source; that is not an independent extension. The code allocates an unused source and a separate clone group from actual CCD paths, never applies a global `SDC_TOPOLOGY_EXTEND`, and never accepts a physical-source/MTT clone as the capture target. It reads back the result after sizing and positioning. Normal shutdown preserves the non-MTT layout at that time, while failed startup restores the pre-start baseline; these temporary changes are not saved to the display configuration database.

> Note: a CCD detach alone is NOT enough — the PnP display device still
> shows up in Settings > Display and can still be extended to. Every
> session end therefore **disables the device** (the whole IddCx/UMDF
> stack goes down), and the next extend session re-enables it
> automatically. Matching is exact on hardware ID `Root\MttVDD`, so other
> vendors' virtual display adapters are untouched.

Driver installation and resolution configuration are covered in [Virtual Display Driver](virtual-display.md).

**The virtual display never lingers** – every exit path tears it down and disables it:

| Exit path | Handling |
|-----------|----------|
| Normal end / peer disconnect / send failure | `vddShutdown()` in `main` cleanup |
| Ctrl+C | Graceful exit, same cleanup |
| Sender console window closed (X) | Detached inside the `CTRL_CLOSE_EVENT` handler |
| Process `exit()` | `atexit(vddShutdown)` fallback |
| GUI "Stop streaming" | `STOP|mivara` over stdin for graceful stop (waits up to 8 s), or Ctrl+Break for a visible console without a pipe; the GUI calls `vddForceDetach()` if the sender had to be hard-killed |

The socket is blocking during the handshake (2 s send timeout) and is
switched to non-blocking for streaming: `send` then returns the exact number
of bytes accepted, and a full buffer is waited out with `select`, so a retry
never duplicates an already-queued prefix. The session ends only after 12 s
without any send progress. A Wi-Fi roam, channel scan or short congestion
burst can therefore no longer tear down a healthy session, while a peer that
really disconnects or goes silent is still noticed and the virtual display is
detached within a bounded time. The receiver's 10 s read timeout is relaxed
to 30 s as the backstop, which must always stay above the sender's tolerance.

### 4 — Frame Streaming

```
Sender    →  capture (extend mode = virtual screen; mirror = primary screen)
          →  draw the mouse cursor into the frame (GetCursorInfo + DrawIconEx)
          →  encode per the negotiated codec:
               H.264/H.265/AV1  → FFmpeg encode (hardware-first, low-latency tuned) → send AU
               raw              → send RGB24 as-is
          →  send [uint32 frame length][frame data]

Receiver  →  read frame header, read frame body
          →  coded → FFmpeg decode → YUV/NV12 texture render
          →  raw → RGB24 texture
          →  aspect-fit the capture size into the window, centred with black bars (never stretched)
          →  SDL_UpdateTexture/YUVTexture → RenderCopy → RenderPresent
```

On Windows the sender prefers **DXGI Desktop Duplication** (`src/capture/capture_dda.cpp`): it takes the composed frame from the compositor into a staging texture and composites the cursor itself, so a capture costs only ~2–6 ms and never waits a refresh interval; one GDI readback seeds the initial background at open so a static desktop is not left with only empty frames. GDI (`GetDC(NULL)` + `BitBlt`) is the automatic fallback and was measured at a fixed ~17–33 ms regardless of the requested area. A hardware encoder (NV12) takes the duplicated BGRA straight into swscale (`encodeBGRA`), skipping the per-frame BGR24 pack; a software encoder (YUV420P) and RAW keep the packed BGR24/RGB24 path, because swscale's BGRA→YUV420P kernel differs from BGR24 by up to 29 levels. When neither the captured desktop nor a cursor **inside the output** changed, nothing is encoded or sent — a control packet the receiver ignores keeps the session alive every 500 ms, and `ACCESS_LOST` (or a failed initial open) is retried with a 2 s → 60 s exponential backoff. The receiver keeps VSync enabled. When later stream bytes are already pending, a bounded catch-up skips stale texture uploads/presents to reach the newest image, but still decodes every coded AU in order and never drops reference frames. `MIVARA_CAPTURE=gdi` forces the GDI path for A/B tests.

Control packets: `0xFFFFFFFF` + `ctrl_type` + body. `CTRL_RESIZE` (extend-mode resolution change) and `CTRL_RECONFIG` (runtime parameter change) both carry a full `HsRequestV2`; the receiver re-inits its decoder and skips to the next keyframe.

Actual bandwidth use per codec is covered in [Performance](performance.md).

### 5 — Sidecar Services

- **Port inspector (17083)**: LIST_TCP / LIST_UDP / LIST_ALL / GET_PORT / KILL_PORT. Port data is collected natively per platform: Linux reads `/proc/net/*` + inode→PID mapping; macOS shells out to `lsof`; Windows uses `GetExtendedTcpTable`/`GetExtendedUdpTable` + `CreateToolhelp32Snapshot`.

> Security note: 17083 requires the 32-byte token of the current authorized 17081 session. It is presented on connect and **re-checked before every request** (including the port listing and kill). The gate is cleared when the session ends, so an already-open sidecar connection loses access on its next request and a new connection with the old token is refused. It is still **unencrypted**, so a device sniffing the link can still read query results or kill requests. Keep it LAN-only.

### 6 — Stitch Channel (software KVM, 17084)

Stitch is **not a display mode**: both ends keep their own physical monitor and desktop, and only keyboard/mouse events travel over TCP 17084, so capture, encoding, the virtual display and the 17081 video protocol are not involved (`HsRequestV2.mode` still only accepts 0/1; a stitch value never appears on 17081). The shared layer lives in `src/kvm/kvm_core.cpp` (sockets/time/auth/heartbeat) and `src/kvm/kvm_target.cpp` (17084 listener, receive policy, session loop); `src/kvm/kvm.cpp` holds the Windows controller and Windows target backend, `src/kvm/kvm_x11.cpp` the Linux/X11 target backend, `src/kvm/kvm_x11_ctl.cpp` the Linux/X11 controller, and `src/kvm/kvm_stub.cpp` covers other platforms.

**Handshake (all network-byte-order `uint32`)**

```
controller → target   KvmHello (16 bytes: magic 'MVK1', version 3, reserved; reserved[0] = peer side)

then, depending on the receiver's Receiving & Security policy:

  open     target → controller   KvmReply (48 bytes: magic, version, status, target virtual-desktop x/y/w/h, reserved, device_id[16])

  password / manual
           target → controller   HsAuthStart (64 bytes, shared with 17081)
           controller → target   HsRequestExtV3 (48 bytes, sender hostname)
           controller → target   HsAuthProof (40 bytes, password mode only)
           target → controller   HsResponseV2 (36 bytes, status below)
           target → controller   KvmReply (48 bytes, HS_OK only, followed by events)

controller → target   KvmEvent (16 bytes: type, a, b, c) × N
```

`KvmReply` status: `0`=OK, `1`=version mismatch, `2`=declined, `3`=busy. `HsResponseV2` reuses the 17081 codes (`0`=OK, `7`=bad password/throttled, `8`=approval timeout, `9`=denied, `10`=peer's password record is corrupt). Event types: `1`=move (target virtual-desktop px), `2`=button (1/2/3/4/5, b=down), `3`=wheel (a=signed delta, b=horizontal), `4`=key (a=down, b=VK, c=scan | extended<<16), `5`=release-all.

The proof binds this connection with the stitch purpose (`purpose=2`): `HMAC-SHA256(purpose_key, "Mivara/v1/auth-proof" ‖ 2 ‖ nonce ‖ KvmHello ‖ HsRequestExtV3)`, and the nonce is fresh every time, so a recorded answer cannot be replayed. 17081 and 17084 share one active-session slot, so while either has a session the other is answered `HS_ERR_BUSY` before authorization. Manual approval is serialized across both ports, and only an explicit refusal arms the 60 s cooldown — a timeout, disconnect or prompt failure releases the slot immediately. Hello / identity / proof are bounded to 3 / 10 / 125 s (140 s total, matching the controller's 120 s password prompt), so an unfinished handshake cannot pin the port. The controller reads the first four bytes to distinguish a direct reply (`MVK1`), an authorization challenge (`TVHA`) and a pre-challenge refusal (`TVHS`). A version-1 controller receives `KVM_ERR_VERSION` and cannot bypass the policy. `KvmHello.reserved[0]` carries **where the target sits from the controller's point of view** (1=left, 2=right, 3=top, 4=bottom; 0 or any other value means unspecified and falls back to right) purely so the approval dialog can name the entry edge. The side itself is controller-only state — the target just injects the absolute coordinates it receives — so switching mid-session needs no protocol message at all.

**Controller side (sender --mode stitch)**

- `WH_MOUSE_LL` / `WH_KEYBOARD_LL` capture local input. The hook callbacks **never do network I/O** (overrunning the system's `LowLevelHooksTimeout` silently removes the hook); they only append to a lock-free SPSC ring drained by a dedicated thread.
- Once Windows clamps the cursor at the virtual-desktop edge, the hook's coordinates stop changing; `RIDEV_INPUTSINK` Raw Input deltas are used instead to detect "still pushing toward the chosen side" and to drive the remote cursor. Three pixels of overshoot enter the remote state and local input is swallowed; motion in any other direction resets the accumulator.
- While remote, moving the peer's cursor back out of **the edge it entered from**, or `Ctrl+Alt+Shift+Q`, hands control back. Enter/leave re-syncs physically held modifiers and mouse buttons so the peer never holds a stuck key. The four layouts: right → leave the local right edge, enter/leave at the peer's left edge; left → local left edge, the peer's right edge; top → local top edge, the peer's bottom edge; bottom → local bottom edge, the peer's top edge.
- The side is set by `--stitch-side left|right|top|bottom` (default `right`); the GUI launches with the receiver's remembered side (`stitch_side.ini`, matched by device id first and then the stored address; `stitch_side` in `config.ini` is only the fallback for a peer with no record), with no launch dialog. A live switch travels over the GUI→sender stdin channel as `STITCH|side=…`: the stdin thread calls `kvmSetControllerSide()`, which queues the request, and the message loop applies it on its 50 ms timer — handing control back and releasing held keys first if the peer currently has it; the chosen side is written back to that receiver's record by device id. `event=start` also reports the device id and current side, so when a receiver already has a remembered side that differs from the launch side (e.g. the first connection from discovery after its IP changed), the GUI sends one more `STITCH|side=…` to correct it.
- Connection/handshake failure and refusal emit their own `STAT|event=error`; state changes emit `STAT|event=stitch|state=local|remote|waiting|…|side=…`, which the home session card renders and turns into the four-way switch (cast, extend and stitch all stay on Home — there is no separate session screen). An **established** session lost to a NIC switch, peer restart or Wi-Fi roam no longer ends the session: `kvmRunControllerResilient` reconnects with 1/2/4/8/16/30 s backoff and emits `state=reconnecting|reason=…|err=…|retry=…|delay_ms=…`, so the GUI keeps that card and its Stop stitch button; a `STITCH|side=…` switch made during the outage is applied to the next hello. A first-connection failure (refused, busy, denied) still reports an error and is not retried.
- Linux/X11 controller (`kvm_x11_ctl.cpp`): XInput2 raw events supply relative motion; entering Remote installs an `XGrabKeyboard` and uses its KeyPress/KeyRelease events for forwarding (the active grab suppresses raw key events), while mouse buttons use passive `XGrabButton` grabs (an active `XGrabPointer` would also suppress raw motion, so it is not used). Before entering it releases keys/buttons the local desktop already saw as down (via XTest) and re-arms that physical state on the peer; leaving sends `RELEASE_ALL` and warps the local pointer back to the edge. XFixes hides the local cursor and Ctrl+Alt+Shift+Q works as on Windows. Native Wayland sessions are not supported.

**Target side (receiver's 17084 service)**

- A dedicated thread listens on 17084, independent of the video listener; it polls the running flag while idle and during a session, and is joined on every exit path.
- The session runs on its own thread so the listener stays responsive: while one is active a second controller receives `KVM_ERR_BUSY` immediately (its hello is read first — closing a socket with unread data turns the close into an RST). The controller drain thread also watches for EOF/errors, so an idle session cannot miss a peer exit indefinitely. Both ends negotiate `KVM_FEATURE_HEARTBEAT` through `KvmHello.reserved[1]` / `KvmReply.reserved`; when supported, bidirectional PING/PONG runs every 3 seconds and 9 seconds without input ends the session and releases held keys. Both receive loops also detect a local suspend/starve clock jump (>3 s between iterations) and restart the receive clock, so a laptop resume is not mistaken for a dead peer. Older peers do not negotiate it and retain TCP keepalive (15 s idle, 3 s probes). A session end logs a stable reason (`peer_closed`/`heartbeat_timeout`/`recv_error|send_error`), and the controller's `kvmRunControllerResilient` reconnects automatically. Local stop uses `shutdown` to wake the sender; the target releases input on EOF, with no second blocking send.
- After a valid `KvmHello` it **enforces the receive policy** (there is no separate stitch-only confirmation): `open` proceeds; `password` verifies the HMAC proof (with the per-source failure throttle); `manual` reuses the 17081 approval path — in GUI mode the app shows the dialog (device name, IP and "Request: stitch control", default deny, 30 s timeout, duplicate requests merged), and a standalone `bin/receiver` falls back to a topmost native Yes/No dialog (default No, auto-declined after 30 s, closed on shutdown, `select`ing the connection while waiting so a vanished controller frees the slot at once). Only after approval does it return the target virtual-desktop metrics and start injecting; an explicit refusal suppresses prompts from that source for 60 s. A missing or corrupt password record answers `HS_ERR_AUTH_CONFIG` (status 10) and is never downgraded to open. A version-1 controller is refused `KVM_ERR_VERSION`.
- Injection is performed by the platform backend: Windows uses `SendInput` (absolute mouse coordinates + `MOUSEEVENTF_VIRTUALDESK`, normalised 0..65535; keyboard prefers scan codes `KEYEVENTF_SCANCODE`, plus the extended flag when needed); Linux/X11 uses XTest (`XTestFakeMotionEvent`/`FakeButtonEvent`/`FakeKeyEvent`, loading `libXtst.so.6` with `dlopen` at runtime, mapping scan codes to evdev and then to X key codes = evdev + 8, with a table for E0-prefixed keys). On session end, disconnect or a clean shutdown every key/button recorded as held is released (a force-terminated process cannot run this — a known limit of "Stop" in receive mode under the GUI's default hidden-console launch).
- Injection is serial on the session thread. `SendInput` cannot cross UIPI into **higher**-integrity windows and cannot target the secure desktop (so Ctrl+Alt+Del cannot be synthesised). A standalone `receiver` is unelevated, so elevated windows receive no stitch input; a receiver launched by the GUI inherits the GUI's administrator token and can type into them.

> Security note: 17084 uses the same authorization policy as 17081 (any / password / manual), which defaults to **allow any connection** on a new install; the channel is **unencrypted** — authorization decides who may connect and does not protect the input events. Keep it LAN-only; on untrusted networks use "password only" or "manual approval".

### 7 — Stitch File Drop (17085, optional)

File drop is a companion channel of a stitch session — **not a display mode and not a new session**: it does not claim the 17081/17084 active-session slot, adds no second approval prompt and is on by default on both ends (either end can turn it off). Windows captures and resolves the drop through `stitchcap.exe` + OLE; Linux/X11 implements the same semantics with an edge XDND window and a temporary XDND source (below). When a Windows controller enables `--file-drop 1` and the Medium-integrity `stitchcap.exe` helper is ready, it sets `KVM_FEATURE_FILE_DROP` in `KvmHello.reserved[1]`; the target echoes it only when `file_drop_accept=1`, the 17085 listener is up and authorization succeeded, then sends one marker plus eight fixed `KvmEvent` frames carrying a 32-byte one-shot token after `KvmReply`. The controller reads this fixed sequence before starting `drainLoop()`, so the 16-byte event stream never desynchronises. 17085 is a separate TCP service: `DropHello` carries the token, transfer id, release point and item/byte limits; manifest, chunks, per-file SHA-256 and a result frame follow. The Windows target stages under `%LOCALAPPDATA%\Mivara\Drop\<pid>\<transfer>-<tick>-<seq>`, verifies every file, then copies the top-level items into the Explorer/Desktop folder under the release point; copy-only, never overwrite, move or delete the source. When the 17085/17087 listener starts, cleanup removes only the current process's own leftovers and subtrees whose owner PID is no longer alive, preserving another live Mivara process's staging (e.g. receiver and controller); legacy pre-pid entries are cleaned only when provably stale (Windows: older than 24 h; POSIX: trailing owner PID dead). Source-side edge capture is done by `stitchcap.exe`: an asInvoker process launched with the shell token (Medium integrity) that owns a 3-pixel topmost strip on the shared edge, reads `CF_HDROP` in `DragEnter`, reports the paths over a pair of one-way named pipes, advertises `DROPEFFECT_COPY` from `DragEnter`/`DragOver` and returns `DROPEFFECT_NONE` from `Drop`, so nothing is copied locally. COPY is mandatory: with a NONE effect OLE never calls `Drop` on release and calls `DragLeave` instead, which clears the capture. The DragEnter report races the edge crossing: when the paths have not arrived yet, the controller leaves the held left button un-armed on the peer and keeps polling the helper for a 200 ms grace window; if the paths arrive it treats the gesture as a file drag. A release inside the window is never decided on arrival: it waits out the 200 ms window and, when the helper has announced a drag but the path list is still being produced (a slow CF_HDROP render, e.g. a cloud/virtual file), up to a 2 s hard cap. A capture that arrives then starts the transfer at the release point; only a gesture with no drag announcement is completed as an ordinary click, and a drag cancelled with Esc/DragLeave is never turned into a copy. Medium is mandatory: a High window cannot receive a Medium Explorer's OLE drop (UIPI).

**Linux/X11**: the controller does not use `stitchcap.exe`. `kvm_x11_ctl.cpp` creates a 3-pixel, override-redirect InputOnly window on the shared edge, advertises `XdndAware` version 5 and takes the local drag's `text/uri-list`; the file name/count is sent as `KVM_EV_DRAG_INFO`/`KVM_EV_DRAG_TEXT`, and the peer draws a `KvmGhostX11` card next to the cursor; when the source sends the Windows Explorer drag image (`DRAG_IMAGE_*`) it is preferred, rendered in ARGB with a compositor and composited opaquely otherwise. On release the controller sends over 17085; `DropHello.x/y` is the most recent remote-cursor position, so the intended workflow is to move the peer cursor over the destination folder first and then drag a local file to the edge. The Linux target's 17085 implementation (the POSIX branch of `drop.cpp`) stages under `$XDG_CACHE_HOME/mivara/drop/<pid>/<8hex-transfer>-<pid>` (cleanup at listener start follows the rules above), verifies SHA-256, and then, if the release point is not (0,0) and lands on an `XdndAware` known file-manager window (matched by `WM_CLASS`: Nautilus, Dolphin, Thunar, PCManFM, Nemo, Caja, ... plus the KDE Plasma/Xfce desktops; terminals and editors are ignored), acts as a temporary XDND source and offers the staged top-level items as `text/uri-list`; only a successful `XdndFinished` counts as delivered (`fallback=0`). With no accepting window, or a forward controller that has never moved the remote cursor (0,0), it copies to `$XDG_DOWNLOAD_DIR/Mivara` (`~/Downloads/Mivara` when unset; override with `MIVARA_DROP_DIR`) and reports `fallback=1`. A reverse transfer is resolved by the receiving controller from its own cursor at release time with the same rules. Cross-OS works the same way: a valid release point from a Windows controller takes the XDND path, and files dragged from a Linux controller are handled by a Windows target through OLE. **Reverse (target → controller)**: a controller with "Allow the peer to send files" advertises `KVM_FEATURE_REVERSE_DROP` in `KvmHello.reserved[1]` and carries the 17087 port in the high 16 bits; after the target echoes it, the controller starts a second `dropServiceRun` on 17087 with its session token. A Linux target with "Drag to the edge to send files" has `sessionBegin` place a 3 px `XdndAware` strip on the edge **facing the controller** (the reverse of `grant.side`); a local drag entering it sends `KVM_EV_RDRAG` plus name/count frames, and a drop sends the local files with `dropSendFiles(DROP_FLAG_REVERSE)` to the controller's 17087. On `KVM_EV_RDRAG` the controller carries the drag back: pushing the remote cursor past the edge calls `leaveRemote(keepHeldInput=true)`, which keeps the target's injected button down, returns to the local desktop and shows the `KvmGhostX11` card/real image; the local release is caught by an active pointer grab or a button poll, forwards the UP to complete the target's drop, and the controller resolves the 17087 destination from its own cursor (XDND/default directory). A Windows target keeps using stitchcap/OLE with the same 17087 protocol; a Linux target works with both Windows and Linux controllers. Wayland has no generic screen-edge drag and is explicitly unsupported.

### 8 — Independent Two-way File Transfer (17086, optional)

The file-transfer page does not use 17084/17085 and needs no active cast or stitch session. The app's `ftClient*` worker connects to the receiver's `ftServiceRun`; `file_transfer_accept=1` is separate from file drop and on by default (it can be turned off). The usual any / password / manual policy still applies (new installs default to allow any connection), with password proofs at `purpose=3` bound to the file hello and device identity. TCP 17086 has its own single-client slot, can coexist with video/stitch, and re-checks the enabled flag before every request. The file-transfer client accepts only numeric IP literals (`AI_NUMERICHOST`/`AI_NUMERICSERV`) and never resolves hostnames; the service still listens on IPv4 only, so Stop/quit cannot block on a synchronous DNS lookup.

Protocol v2 requires both ends to be the same build. The handshake uses 16-byte `MVF1` hello/reply frames; non-open modes reuse the standard challenge, identity, password proof and `HsResponseV2`, followed by the file reply after authorization. The service then **unconditionally sends one INFO frame** (device name, ≤31 bytes); the client reads it after BOTH handshake success paths and before emitting READY, and treats a missing/garbled frame as a protocol failure. Subsequent 16-byte frames carry magic, version, type, network-order payload length and reserved fields, with a 4 MiB payload ceiling. HOME/ROOTS/LIST browse directories; each LIST entry is `flags (u8: bit0 directory, bit1 hidden) + name + size (u64) + mtime (u64)`. PUT_BEGIN/GET start upload/download; MKDIR (parent directory + one component) creates one folder in the current remote directory and returns its final path; DATA uses 64 KiB chunks, END carries SHA-256, RESULT reports status and ABORT removes the temporary file. Paths are length-prefixed UTF-8 and never pass through STAT/stdin. Each operation handles one regular file up to 64 GiB; listings cap at 1000 entries and skip symlinks, reparse points and special files; hidden entries are filtered by the UI only and are not an access control. Wire names are checked with a platform-independent rule (one UTF-8 component, ≤1024 bytes, no `/`, `\`, NUL, control characters, `.` or `..`); local filesystem rules are applied only when creating a local file/folder, so a Windows client can display a POSIX `a:b` and only gets a local path error on download or creation (recoverable; the connection stays open). The receiver canonicalizes and pins the destination directory with a handle, walks child directories without following links, creates an exclusive temporary file relative to that handle, verifies size/hash and commits without replacement; collision suffixes ` (n)` are kept and the stem is truncated on a full UTF-8 character boundary to the target filesystem's component limit. Folder creation is handle-relative too (the Windows parent handle needs `FILE_ADD_SUBDIRECTORY`) and never replaces an existing name. A same-directory temp-name race remains if the directory is concurrently writable; sources are never moved or deleted. SDL consumes a bounded structured event queue while peer-network operations and file-content transfers stay off the GUI thread; local home resolution and directory enumeration are currently synchronous on the GUI thread. Multi-select is a GUI-side queue running one operation at a time; cancelling an upload sends ABORT and reuses the connection, while cancelling a download needs a disconnect. The page can live in the main window or in its own SDL window (own renderer and button list); `file_transfer_detach` decides whether it opens detached next time. Stop releases a password wait and joins the worker. The listener is currently IPv4-only.

### 9 — Clipboard Sync (17088, optional)

Clipboard sync is a companion channel of an active sender session; it **creates no session of its own and has no separate authentication**. After the 17081 grant (cast/extend), or while the stitch controller runs (17084 — the client starts before `kvmRunControllerResilient` and follows its automatic reconnect), the sender dials the receiver's 17088. The receiver admits only the **peer address of the current 17081 or 17084 session** (the link closes when that session ends) and only while `clipboard_sync` is enabled, so no second password or approval prompt appears. One TCP connection carries both directions: `ClipHello`/`ClipReply` (12 bytes each) followed by framed messages carrying text (UTF-8), images (`CF_DIB` without the 14-byte BMP file header, or PNG) and **regular-file lists**. Each side polls its clipboard every ~350 ms (on Windows it first checks `GetClipboardSequenceNumber`, so an unchanged clipboard is never opened), compares an FNV signature, sends changes only and records a received value's signature so it is not echoed. Limits (skip, never truncate): text 1 MiB, images 32 MiB, files 64 items / 256 MiB per file / 256 MiB total. Files use an **eager copy** model: the sender reads regular files (directories are skipped, duplicate basenames keep the first), the receiver writes them under `%LOCALAPPDATA%\Mivara\Clipboard\recv-…` (Linux `$XDG_CACHE_HOME/mivara/clipboard/recv-…`), verifies SHA-256 per file and then puts the local paths on its clipboard (`CF_HDROP` on Windows, `text/uri-list` on Linux), so a normal paste works. Aborted or interrupted lists delete their partial folder; completed folders are pruned to the newest 7. The transport is a non-blocking event loop with a bounded outbound buffer, so large transfers in both directions interleave instead of deadlocking. The switch is live: the sender accepts `CLIP|enabled=0|1` on stdin and the receiver re-reads config.ini on `RX|reload`. Windows uses the native clipboard; macOS uses `pbpaste`/`pbcopy` (text only), Linux uses `wl-paste`/`wl-copy`, `xclip` or `xsel` (text, `image/bmp`, `image/png`, `text/uri-list`), and a missing tool logs one `[clip] no clipboard tool found` warning and disables the feature (the `.deb` depends on `xclip | wl-clipboard`; portable-bundle users must install it). Content is plaintext; text is never persisted, and files land in the private temp folder above.

## Protocol Reference

| Item | Value |
|------|-------|
| Handshake magic | `0x54564853` (`'TVHS'`) |
| Protocol version | `4` |
| Handshake request `HsRequestV2` | 48 bytes (12 × `uint32`) |
| Authorization challenge `HsAuthStart` | 64 bytes (mode, KDF params, salt, nonce) |
| Identity extension `HsRequestExtV3` | 48 bytes (sender hostname) |
| Password proof `HsAuthProof` | 40 bytes (HMAC-SHA256) |
| Handshake response `HsResponseV2` | 36 bytes |
| Session token `HsResponseExtV3` | 60 bytes (32-byte token + 16-byte device id, OK only) |
| Byte order | Network byte order (all `uint32`) |
| Frame packet | `[uint32 frame length][frame data]` |
| Control packet | `uint32 0xFFFFFFFF` + `uint32 ctrl_type` + body |
| Resolution change | Control `CTRL_RESIZE`, body = full `HsRequestV2` |
| Runtime reconfigure | Control `CTRL_RECONFIG`, body = full `HsRequestV2` |

| Field | Values |
|-------|--------|
| `mode` | `0`=mirror　`1`=extend (stitch does not use this protocol; see the [17084 channel](#6--stitch-channel-software-kvm-17084)) |
| `codec` | `0`=raw　`1`=reserved　`2`=H.264　`3`=H.265　`4`=AV1 |
| `codec_flags` | `bit0` = sender wants hardware encode |
| `status` | `0`=OK　`1`=version　`2`=codec　`3`=dims　`4`=decoder　`5`=legacy　`6`=busy　`7`=password/throttled　`8`=approval timeout　`9`=denied　`10`=auth record corrupt |
| `bitrate_kbps` | `0` = quality (CRF) mode |
| `gop_frames` | `0` = default `2*fps` |

Field-level layout is in “[2 — Extend Handshake](#2--extend-handshake)” above.

## Codecs

| Codec | Notes | Default |
|-------|-------|---------|
| **H.264** | Balanced quality/latency; hardware (NVENC/QSV/AMF/VAAPI) first, falls back to OpenH264 (libopenh264) | ✅ |
| **H.265** | Better quality per bitrate; hardware first, falls back to Kvazaar (libkvazaar; width/height must be multiples of 8) | |
| **AV1** | Best compression; hardware first, falls back to SVT-AV1 | |
| **Raw** | Lossless RGB24, highest bandwidth; CLI-only (`--codec raw`) for local diagnostics | |

Low-latency tuning: no B-frames, `zerolatency`, GOP = 2×fps, immediate IDR after resize. Software encoders use slice threading (2–4 threads by CPU core count) so frame threading never adds a frame of delay. The receiver decodes with a multi-threaded software decoder by default (frame + slice threading: about one extra frame of latency, but a single thread cannot carry a 1440p live stream). On Windows, `MIVARA_DECODE=hw` enables D3D11VA hardware decoding (measured 11.7 ms/frame of readback at 1440p versus 5.3 ms for four-thread software, so it is not the default). 4:4:4 always stays on software. If a hardware decoder opens but emits no frame for eight consecutive AUs (some drivers fail silently), it is rebuilt in software and the stream resynchronises on the next keyframe instead of going black or dropping the session. For desktop text, enable 4:4:4 chroma in Settings (software encoders only).

Bandwidth and latency figures are in [Performance](performance.md).
