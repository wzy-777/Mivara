# 网络与防火墙

> [文档索引](../README.md) · [返回 README](../../README.md) · [English](../en/network.md)

本页说明 Mivara 在局域网中使用的端口、接收端需要放行的防火墙规则，以及链路层面的要求。完整的端口定义与各服务的协议用途见[架构与协议 · 网络端口](architecture.md#网络端口)，本页不再重复端口表。

> **仅限可信局域网。** Mivara 的接收端默认**允许任意连接**（新装或 `config.ini` 缺少 `auth_mode` 时；值未知/损坏则回退为每次手动授权），8082/8083 也只接受当前会话令牌；但所有通道**都不加密**，授权只决定谁能接入。默认配置下，同一局域网内任何能访问 8081/8084/8086/8085/8087 的设备都能投屏、注入键鼠、浏览/上传/下载文件，拼接时还能向本机写文件，而画面、剪切板文本与文件内容均不加密（8088 只接受当前会话的对端地址）。「允许任意连接」会向接入方下发本次会话令牌，8082（计算卸载）与 8083（端口检查，可结束进程）也随之对其开放。在不可信网络请改为「仅允许密码连接」或「每次手动授权」。请勿将 UDP 1900 或 TCP 8081–8088 暴露到公网，也不要为它们做端口转发。完整威胁模型见 [SECURITY.md](../../SECURITY.md)。

## 防火墙规则（接收端）

接收端需要接受发送端的发现请求与视频流。首次运行时 Windows 可能弹出防火墙授权提示；如果已拒绝，或使用自定义防火墙/安全组，可按下列命令手动放行。下列 1900 与 8081–8086、8088 是接收端规则；8087 是拼接控制端的反向监听端口，不是接收端端口，只有作为控制端、需要接收被控端回传文件时才需放行。

```powershell
# Windows（管理员 PowerShell）
New-NetFirewallRule -DisplayName "Mivara SSDP"    -Direction Inbound -Protocol UDP -LocalPort 1900 -Action Allow
New-NetFirewallRule -DisplayName "Mivara Stream"  -Direction Inbound -Protocol TCP -LocalPort 8081 -Action Allow
New-NetFirewallRule -DisplayName "Mivara Compute" -Direction Inbound -Protocol TCP -LocalPort 8082 -Action Allow
New-NetFirewallRule -DisplayName "Mivara Ports"   -Direction Inbound -Protocol TCP -LocalPort 8083 -Action Allow
New-NetFirewallRule -DisplayName "Mivara Stitch"  -Direction Inbound -Protocol TCP -LocalPort 8084 -Action Allow
# 拼接文件投放（默认开启，可关闭）：
New-NetFirewallRule -DisplayName "Mivara FileDrop" -Direction Inbound -Protocol TCP -LocalPort 8085 -Action Allow
# 双向文件传输（默认开启，可关闭）：
New-NetFirewallRule -DisplayName "Mivara FileTransfer" -Direction Inbound -Protocol TCP -LocalPort 8086 -Action Allow
# 控制端（反向投放）：仅当本机作为拼接控制端、接收被控端回传的文件时需要放行：
New-NetFirewallRule -DisplayName "Mivara FileDrop Reverse" -Direction Inbound -Protocol TCP -LocalPort 8087 -Action Allow
# 剪切板同步（默认开启，可关闭；只接受当前投屏/拼接会话的对端地址）：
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
# 控制端（反向投放），仅控制端需要：
sudo ufw allow 8087/tcp comment 'Mivara Stitch File Drop Reverse (controller side)'
sudo ufw allow 8088/tcp comment 'Mivara Clipboard Sync'
```

## 授权与附加服务安全提示

- **8081 / 8084** 执行接收端「设置 → 接收与安全」里的同一策略：允许任意连接 / 仅密码 / 每次手动授权，新装默认为**允许任意连接**（`config.ini` 的 `auth_mode` 缺失时同样如此；值未知或损坏时回退为每次手动授权）。两者共享同一个活动会话槽：任一端已有会话时，另一端的连接直接收到「忙」。密码只在本机保存 PBKDF2 记录，验证用一次性随机数 + 按端口用途分离的 HMAC 应答，密码不出网；但**画面与键鼠事件不加密**。
- **8082 / 8083** 需要本次已授权 8081 会话的 32 字节令牌：连接时出示，之后**每个请求前**都会重新校验，会话结束即失效——已建立的旁路连接会在下一次请求时断开，旧令牌的新连接也会被拒绝。它们仍不加密，因此能窃听链路的设备仍可读取查询结果或终止进程请求。
- **8085** 是拼接文件投放的伴随通道（可选，两端默认开启；可关闭）：接收端由当前拼接会话生成一次性 32 字节令牌，在 8084 授权成功后下发，8085 连接出示令牌才被接受，会话结束即失效。**8087** 是同一条通道的反向（被控端 → 控制端）监听端口：控制端在自己的握手帧里通告该端口，被控端把文件发到控制端的 8087。它不能复用 8085，因为控制端常常同时开着接收（`receiver.exe` 已占用 8085），旧实现因此绑定失败、反向传输一律被拒为授权失败。它不占用 8084/8081 的活动会话槽，也不额外弹授权框；但通道不加密，**能嗅探 8084 的设备可以截获令牌并抢连 8085 写入文件**。默认开启后，请只在可信网络使用，并把接收目录视为该会话可写的位置。
- **8086** 是独立双向文件传输（可选，默认开启；可关闭）：通过 8081/8084 相同的接收策略，但使用独立授权用途、独立单客户端槽，不占用视频/拼接会话。授权后可浏览目录、上传/下载文件（支持多选排队）并在当前目录新建文件夹；开关在每个请求前重新检查。协议为 v2（目录项含隐藏标记与修改时间，握手后对端上报设备名，新增 MKDIR），**两端必须同时升级**，旧端会收到版本不兼容。客户端只连接最近连接中记录的数字 IP，不解析主机名；服务端仅监听 IPv4。目录和文件内容均为明文，能嗅探链路的设备可读取它们，请在不可信网络关闭，只对完全信任的对端开启。
- **8088** 是剪切板同步（可选，默认开启；可关闭）：同步文本、图片和普通文件。它不单独认证，只接受**当前已授权的 8081 投屏/扩展或 8084 拼接会话的对端源地址**，会话结束后立即关闭，因此不会因为新端口而扩大准入范围。但链路是明文的：能嗅探 8088 的设备可以读到同步的文本、图片和文件内容。文本不落盘；文件由发送端立即推送，接收端写入 `%LOCALAPPDATA%\Mivara\Clipboard`（Linux 为 `$XDG_CACHE_HOME/mivara/clipboard`）下的私有临时目录，逐文件校验 SHA-256，跳过目录，最多 64 项 / 单文件 256 MiB / 合计 256 MiB。请在不可信网络关闭「连接时同步剪切板」；Linux 端需要 xclip/xsel（X11）或 wl-clipboard（Wayland）：`.deb` 已声明 `xclip | wl-clipboard` 依赖并自动安装，通用包用户需自行安装，缺失时该功能不可用并在日志中告警（安装后需重启 Mivara）；macOS 仅支持文本。
- 「允许任意连接」是新装默认：等于对任何可达设备放行，可投屏、注入键鼠、浏览/上传/下载文件，拼接时还能写文件；只在完全可信的网络里使用，否则改为「仅密码」或「每次手动授权」。
- 请只在可信局域网内使用，不要将这些端口暴露到公网，也不要通过路由器做端口转发。

## 网络要求

- 所有设备同一子网
- 多播依赖交换机 IGMP snooping 配置；**多播被拦截时用直连模式**（`sender <IP>`）
- 1080p@60 建议千兆有线；5 GHz WiFi 可用于较低分辨率
