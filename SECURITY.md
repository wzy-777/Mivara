# Security Policy / 安全策略

Mivara (幻屏) is a LAN-only screen-mirroring tool. This document describes how to report a vulnerability, what is and is not considered a vulnerability, and the security model of the shipped services.

Mivara（幻屏）是一个仅限局域网使用的投屏工具。本文说明如何报告安全问题、哪些属于/不属于安全漏洞，以及各服务的安全模型。

## Supported Versions / 支持版本

Security fixes are provided for the **0.11.x** release line only. Older releases receive no fixes; upgrade to the latest release before reporting an issue.

仅对 **0.11.x** 版本线提供安全修复。更早的版本不再修复；报告问题前请先升级到最新版本。

## Reporting a Vulnerability / 报告漏洞

Please use **GitHub private vulnerability reporting** (Security Advisories) at <https://github.com/wzy-777/Mivara/security/advisories/new>. This keeps the report private until a fix is available.

请优先使用 GitHub 的**私密漏洞报告**（Security Advisories）：<https://github.com/wzy-777/Mivara/security/advisories/new>。修复发布前，报告内容保持私密。

If private reporting is unavailable, open a regular [issue](https://github.com/wzy-777/Mivara/issues) that says a private channel is needed — **without exploit details, steps to reproduce, or proof-of-concept code**.

如果无法使用私密报告，请开一个普通 [issue](https://github.com/wzy-777/Mivara/issues) 说明需要私密沟通渠道即可——**不要在 issue 中包含利用细节、复现步骤或 PoC 代码**。

- We aim to acknowledge a report within **7 days**.
- We aim to fix or publicly disclose the issue within **90 days** of acknowledgement.
- Please do **not** publish details before a fix or coordinated disclosure date is agreed.
- 我们力争在 **7 天内**确认收到报告。
- 我们力争在确认后 **90 天内**完成修复或公开披露。
- 在修复完成或双方约定的披露日期之前，请**不要**公开细节。

## Threat Model / 威胁模型

The following are **design limitations of a LAN-only tool, not vulnerabilities by themselves**. Reports that depend on them being different are out of scope unless they demonstrate a concrete impact beyond what is described here.

以下是这类仅限局域网工具**固有的设计取舍，本身不构成安全漏洞**。除非能证明超出下述范围的具体影响，否则仅依赖这些取舍的报告不在受理范围内。

- **The default configuration admits any host on the LAN.** A stock install — and any install whose `config.ini` lacks these keys — starts receiving automatically, uses the "allow any connection" (open) policy, accepts files from the peer, sends files dragged to the edge, and has file transfer enabled. On Windows it also launches at logon; on other platforms the launch-at-logon value is cleared at startup and the switch shows off. Under this default, any device on the same LAN that can reach TCP 8081, 8084, 8086, 8085 or 8087 is admitted: it can mirror the screen, inject keyboard and mouse input, browse, upload and download files, and during a stitch session write files into the user-writable folders described below. Because the open policy admits peers without authentication and hands them the session token, 8082 (compute offload) and 8083 (port inspector, which can terminate processes) are reachable by that device too. Neither video nor file content is encrypted, and peers are not authenticated. On an untrusted network, switch the policy to password-only or manual approval. The only fail-closed exception is a corrupt or unrecognized `auth_mode` value, which is treated as manual approval; that covers corrupt values only and does not change the new-install default.
- **默认配置允许局域网内任意主机接入。** 新安装（以及 `config.ini` 缺少这些键的安装）会自动开启接收、使用「允许任意连接」（open）策略、允许对端发送文件、开启拖拽到边缘发送文件，并开启文件传输；Windows 上还会开机自启动，其他平台启动时会清零该项、开关显示为关。按此默认配置，同一局域网内任何能访问 TCP 8081、8084、8086、8085、8087 的设备都能接入：可投屏、注入键鼠输入、浏览/上传/下载文件，并在拼接会话期间向下列用户可写目录写入文件。「允许任意连接」会向接入方下发本次会话令牌，8082（计算卸载）与 8083（端口检查，可结束进程）也随之对其开放。画面与文件内容均不加密，对端也不进行身份认证。在不可信网络中，请把策略改为「仅允许密码连接」或「每次手动授权」。唯一的失败关闭例外是 `auth_mode` 的值损坏或无法识别时按手动授权处理；这只针对损坏值，不改变新装默认。
- **No transport encryption.** TCP 8081 (video + authorization), 8082 (RLE compute offload), 8083 (port inspector), 8084 (stitch KVM), 8085 (stitch file drop), 8086 (two-way file transfer) and 8087 (reverse stitch file drop listener) are plaintext, and the sender does not verify the receiver's identity. SSDP discovery uses unauthenticated UDP 1900. Anyone who can reach these ports on the LAN can talk to them and can read the traffic. The stitch controller's automatic reconnect dials the same numeric peer address without an identity proof; after a network change that address could belong to a different host. The configured authorization policy is still enforced on the new session, but it is the only gate.
- **无传输加密。** TCP 8081（视频 + 授权）、8082（RLE 计算卸载）、8083（端口检查）、8084（拼接 KVM）、8085（拼接文件投放）、8086（双向文件传输）与 8087（反向拼接文件投放监听）均为明文，且发送端不验证接收端身份；SSDP 发现使用无认证的 UDP 1900。局域网内任何能访问这些端口的设备都可以与之通信并读取流量。拼接控制器的自动重连会向同一数字地址重新连接且不验证对端身份；网络切换后该地址可能属于另一台主机。新会话仍执行配置的授权策略，但这也是唯一的准入条件。
- **8081 admission control is receiver-side only.** The receiver applies open / password / manual approval; a new install defaults to open ("allow any connection"), so any LAN peer that can reach 8081 is admitted unless the user changes the policy. This decides *who may start a session*; it does not encrypt the picture, and it does not authenticate the receiver to the sender.
- **8081 的准入控制仅在接收端。** 接收端执行「任意 / 密码 / 手动授权」策略，新装默认允许任意连接（open），因此除非用户修改策略，局域网内任何能访问 8081 的设备都会被准入。它只决定**谁可以建立会话**，不加密画面，也不向发送端证明接收端身份。
- **The connection password is a short admission secret, not a strong key.** It is 4–8 printable ASCII characters and only meant to gate a trusted LAN. Letters are matched case-insensitively: A–Z are folded to a–z before PBKDF2, which lowers each letter from about 5.7 to 4.7 bits and shrinks an 8-character password's search space by up to 256×. The receiver stores a PBKDF2 record and never receives the plaintext; the proof is domain-separated per port (8081 / 8084 / 8086), binds a fresh nonce and the exact request bytes, and new records use 300,000 PBKDF2 iterations (existing records keep the count they were created with). Online guessing is throttled per source across all three ports. Two limitations remain by design: a device that captures a challenge and proof can brute-force a short password offline, and a leaked `config.ini` is credential-equivalent — a symmetric verifier cannot prevent either. Moving to an audited aPAKE is the long-term fix; this release does not claim one.
- **连接密码是短准入口令，不是强密钥。** 密码为 4–8 个可打印 ASCII 字符，仅用于可信局域网内的准入。字母不区分大小写：PBKDF2 前会把 A–Z 折叠为 a–z，每个字母的信息量约从 5.7 bit 降到 4.7 bit，8 字符密码的搜索空间最多缩小 256 倍。接收端只保存 PBKDF2 记录、永不接触明文；证明按端口用途分离（8081、8084 与 8086 不同），绑定每次新生成的随机数与完整请求字节；新设置的密码使用 300000 次 PBKDF2 迭代（旧记录保留创建时的次数）。在线猜测在 8081/8084/8086 间共享按来源节流。仍有两项设计内限制：截获挑战与证明的设备可离线暴力破解短密码；`config.ini` 泄露等价于凭据泄露——对称校验记录无法避免这两点。长期方案是迁移到经过审计的 aPAKE，本版本不作此宣称。
- **8082/8083 token gate.** Both services require the 32-byte token of the current authorized 8081 session, read it on connect and **re-check it before every request** (including before 8083's port listing and kill). The token is cleared when the session ends, so an already-open sidecar connection loses access on its next request and a new connection with the old token is refused. The token travels in the clear, so a LAN peer that can sniff the live session can replay it while that session lives. Neither service is encrypted.
- **8082/8083 的令牌门。** 两个服务都要求当前已授权 8081 会话的 32 字节令牌：建连时读取一次，并在**每个请求前重新校验**（包括 8083 的端口列举与结束进程之前）。会话结束即清空令牌，因此已建立的旁路连接会在下一次请求时失去权限，携带旧令牌的新连接会被拒绝。令牌明文传输，能窃听该会话的局域网设备可在会话存续期间重放。两者均不加密。
- **8084 injects keyboard and mouse input.** It obeys the same 8081 policy (open / password / manual; open by default) and adds no second confirmation. 8081 and 8084 share one active-session slot: while either port has a session, the other answers BUSY, and an unauthenticated handshake never holds the slot. Manual approval is serialized across both ports (one prompt at a time; a second device gets BUSY). Under manual approval the target shows a prompt (default deny, 30 s timeout). Only an explicit refusal suppresses prompts from that source IP for 60 s — a timeout, peer disconnect, prompt failure or a late allow after the deadline releases the slot without arming the cooldown. The channel is unencrypted, so authorization is the only gate.
- **Stitch file drop (8085) is a switchable, copy-only file-write capability.** It is on by default on both ends and can be disabled in Settings; it reuses the 8084 admission result and is not treated as a separate trust boundary: after authorization the target generates a one-shot 32-byte token, hands it over 8084 in plaintext, and 8085 accepts only a connection carrying that token while the stitch session is alive. A device that can sniff the LAN can capture the token and race the controller, so **authorizing stitch also authorizes that peer to write files into user-writable folders for the session**. The target copies only into the Explorer/Desktop folder under the release point (falling back to `%USERPROFILE%\Downloads\Mivara`, or `%LOCALAPPDATA%\Mivara\Received` when Downloads is not a local fixed drive), rejects system/startup locations, reparse points, volume roots and non-local fixed drives, verifies every file's SHA-256, renames collisions, and **never overwrites, moves or deletes the source**; limits are 1000 items / 2 GiB. A receiver launched from the GUI inherits the administrator token, so the write happens at high integrity. The source-side helper `stitchcap.exe` runs at Medium integrity, only reads the dragged paths and returns `DROPEFFECT_NONE`; it never copies anything locally. While a drag is carried across, the source also sends the item's Explorer drag image (thumbnail/icon plus the filename label, up to 36,864 premultiplied pixels) over 8084 in plaintext so the peer can draw the ghost; it is display-only, but a LAN observer can see that image even if the drop is cancelled.
- **8084 注入键盘与鼠标输入。** 它与 8081 使用同一策略（任意 / 密码 / 手动，默认任意），不再额外增加一次确认。8081 与 8084 共用一个活动会话槽：任一端有会话时，另一端返回 BUSY；未认证的握手不会占住该槽。手动授权在两个端口间串行（同一时刻只有一个弹窗；第二个设备返回 BUSY）。手动授权时接收端弹窗（默认拒绝，30 秒超时）。只有**明确拒绝**才会在 60 秒内抑制该源 IP 的弹窗——超时、对端断开、弹窗失败或超过截止时间的“允许”都会直接释放槽位，不写冷却。通道不加密，因此授权就是唯一关卡。
- **拼接文件投放（8085）是可开关的、仅复制的文件写入能力。** 两端默认开启，可在设置里分别关闭；它复用 8084 的准入结果，不单独视为新的信任边界：授权成功后接收端生成一次性 32 字节令牌，经 8084 明文下发，8085 只接受携带该令牌、且当前拼接会话仍存续的连接。令牌可被同网嗅探者截获并抢连，因此**授权拼接 = 授权该对端在会话期间向本机用户可写目录写入文件**。接收端只复制到松手位置所在的资源管理器/桌面文件夹（默认回退到 `%USERPROFILE%\Downloads\Mivara`；若该目录不在本地固定卷，则回退到 `%LOCALAPPDATA%\Mivara\Received`），拒绝系统/启动目录、重解析点、卷根与非本地固定卷，逐文件校验 SHA-256，同名自动改名，**绝不覆盖、绝不移动或删除源文件**；上限 1000 项 / 2 GiB。经 GUI 启动的接收端继承管理员令牌，因此该写入发生在高完整性进程中。发送端辅助进程 `stitchcap.exe` 以 Medium 完整性运行，只读取拖拽路径并返回 `DROPEFFECT_NONE`，不在本机复制任何文件。拖拽跨屏期间，源端还会经 8084 明文发送该文件的 Explorer 拖拽图（缩略图/图标连同文件名标签，最多 36,864 个预乘像素）供对端绘制拖拽卡片；它仅用于显示，但局域网嗅探者即使拖拽最终取消也能看到该图像。
- **Two-way file transfer (8086) grants remote read and write access.** It is separately switchable and on by default; the normal open / password / manual policy still applies with a file-specific proof purpose (protocol v2, both ends must match), and manual approval explicitly identifies browse/upload/download access. It has its own single-client slot and can coexist with video or stitch. The enabled flag is re-checked before every request. Authorization also permits creating one folder in a directory (MKDIR) and reports a hidden/mtime display hint for each entry; hidden is a UI filter, not an access control. The selected base directory is canonicalized once and then pinned by an OS directory handle; child directories are walked without following symlinks/reparse points, and the final file is opened without following links. Folder creation is relative to the same pinned parent (Windows requests `FILE_ADD_SUBDIRECTORY` on that handle) and refuses to replace an existing name. Reads, temporary creation and commit are anchored to the pinned directory (handle-relative on POSIX; canonical path plus parent-object identity verification on Windows), commit refuses to replace an existing name, and POSIX re-checks that the published name still denotes the inode this transfer wrote before reporting success. Special files are refused; the source is opened read-only. Frames are length-bounded, data is SHA-256 verified, and the destination uses an exclusive same-directory `.part` file. A same-directory temporary-name race remains if the destination directory is concurrently writable by another principal, so this is not a claim of TOCTOU-free operation. Paths and contents are plaintext, the peer is not authenticated by the password exchange, and a GUI-launched receiver on Windows inherits administrator rights. Only keep this enabled for a fully trusted peer on a trusted LAN.
- **Elevation.** `sender` and `app` embed a `requireAdministrator` manifest. A `receiver` launched by the GUI inherits that elevated token and can inject into elevated windows; a standalone `receiver.exe` is unelevated, and UIPI blocks injection into higher-integrity windows.
- **双向文件传输（8086）授予对端远程读写能力。** 它使用独立开关且默认开启；仍执行任意 / 密码 / 手动授权策略，密码证明有独立文件用途（协议 v2，两端必须同版本），手动弹窗明确说明浏览、上传和下载权限。服务使用独立单客户端槽，可与视频或拼接并存；每个请求前重新检查开关。授权还允许在目录中新建一个文件夹（MKDIR），并上报每项的隐藏标记与修改时间；隐藏只是界面过滤，不是访问控制。选定基目录先规范化一次，然后由操作系统目录句柄固定；子目录逐级以不跟随符号链接/重解析点的方式打开，最终文件同样不跟随链接。新建文件夹相对同一固定父目录执行（Windows 在该句柄上请求 `FILE_ADD_SUBDIRECTORY`），且不覆盖已有名称。读取、临时文件创建和提交都锚定到该固定目录（POSIX 相对目录 fd；Windows 使用规范路径并校验父目录对象身份），提交不覆盖已有名称；POSIX 在报告成功前还会复核发布后的名称仍指向本次写入的 inode。特殊文件被拒绝，源文件只读。帧有长度上限，数据经 SHA-256 校验，目标端使用独占的同目录 `.part` 临时文件。若目标目录可被其他主体并发写入，同目录临时文件名仍存在竞态，因此不宣称完全消除 TOCTOU。路径与内容均为明文，密码交换不验证对端身份，Windows 下 GUI 启动的接收端还会继承管理员权限；只能在可信局域网中为完全信任的对端保持开启。
- **权限提升。** `sender` 与 `app` 内嵌 `requireAdministrator` 清单。由 GUI 启动的 `receiver` 会继承该管理员令牌，因而能向高权限窗口注入输入；独立运行的 `receiver.exe` 未被提升，受 UIPI 限制无法向更高完整性级别的窗口注入。
- **Virtual display (VDD) settings file.** In extend mode the sender appends a missing receiver resolution to `vdd_settings.xml` by default, using a backup plus validated replace, and it refuses to modify the file while any VDD CCD path is active. Set `vdd_mode_write=never` in `config.ini` to forbid the write entirely (the GUI does not offer this toggle).
- **虚拟显示器（VDD）配置文件。** 扩展模式下，发送端默认会把缺失的接收端分辨率追加到 `vdd_settings.xml`（写入前先备份、写入后校验），且在任何 VDD CCD 路径处于活动状态时拒绝修改。可在 `config.ini` 设置 `vdd_mode_write=never` 完全禁止写入（GUI 不提供该开关）。
- **Updater.** The in-app updater fetches a signed `latest.json` over HTTPS from `github.com/wzy-777/Mivara` and the `mivara.link` mirror, verifies its Ed25519 signature against a pinned public key, and downloads only the URL/SHA-256/size named inside that signed manifest. Redirects are restricted to `github.com` / `*.githubusercontent.com` / `mivara.link` / `www.mivara.link`, versions are validated to a fixed charset, and any signature, schema, key-id or version-rollback failure is fail-closed: the client never falls back to an unsigned in-app install. The legacy `SHA256SUMS*.txt` path remains only for older clients and as a diagnostic.
- **更新器。** 应用内更新通过 HTTPS 从 `github.com/wzy-777/Mivara` 与 `mivara.link` 镜像获取带 Ed25519 签名的 `latest.json`，用内置公钥验签，并只下载签名清单中声明的 URL / SHA-256 / 大小。重定向仅允许 `github.com` / `*.githubusercontent.com` / `mivara.link` / `www.mivara.link`，版本按固定字符集校验；签名、格式、密钥 ID 或版本回退任一失败都按 fail-closed 处理，**不会回退到未签名的应用内安装**。旧的 `SHA256SUMS*.txt` 链路仅保留给旧客户端和诊断使用。

## Out of Scope / 不在受理范围

- Using a documented plaintext service, or the documented "allow any connection" policy — including the default open configuration — on a trusted LAN (see Threat Model above).
- Resource-exhaustion denial of service.
- Attacks requiring physical access to a device.
- Issues in unsupported versions.
- Social engineering.
- Issues that require an already-compromised host.
- 在可信局域网内使用文档中已说明的明文服务，或使用文档中已说明的「允许任意连接」策略（包括默认的开放配置）（见上文威胁模型）。
- 资源耗尽型拒绝服务。
- 需要物理接触设备的攻击。
- 不受支持版本中的问题。
- 社会工程学攻击。
- 需要主机已被攻陷才能成立的问题。

## Safe Harbor / 安全港

Good-faith security research is welcome. We will not pursue or support legal action against researchers who avoid privacy violations, data destruction and disruption of services, and who follow the reporting process above.

我们欢迎善意的安全研究。对于避免侵犯隐私、破坏数据、干扰服务，并按上述流程报告的研究者，我们不会追究或支持任何法律行动。

## A Note on Release Artifacts / 关于发布产物

The Windows installer is **not code-signed yet**. Before running a downloaded installer, verify its SHA-256 against the published `SHA256SUMS.txt` (see [CODE_SIGNING_POLICY.md](CODE_SIGNING_POLICY.md) for the signing plan).

Windows 安装包**目前尚未进行代码签名**。运行下载的安装包前，请对照发布的 `SHA256SUMS.txt` 校验其 SHA-256（签名计划见 [CODE_SIGNING_POLICY.md](CODE_SIGNING_POLICY.md)）。
