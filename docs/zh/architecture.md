# 架构与协议

> [文档索引](../README.md) · [返回 README](../../README.md) · [English](../en/architecture.md)

本页说明 Mivara（幻屏）的目录结构、可执行程序、网络端口、一次会话从发现到收尾的完整流程，以及协议 v4 与连接授权的常量与编码选项。安装与构建步骤见[构建与打包](building.md)，日常使用见[使用指南](usage.md)，排障见[故障排除](troubleshooting.md)。

## 目录结构

```
Mivara/
├── makefile                  # 跨平台构建（Linux/macOS/Windows MinGW）
├── src/                      # 根目录只放三个可执行入口与版本号；其余按功能模块分目录
│   ├── app.cpp               # 图形启动器入口（SDL2 + SDL2_ttf）：左侧导航 + 主页/设置（历史内嵌主页）
│   ├── sender.cpp            # 采集、握手、推流入口
│   ├── receiver.cpp          # 全屏显示、SSDP 广播、计算服务、端口服务、拼接目标端入口
│   ├── version.h             # 版本号唯一来源（C++ 与 Inno Setup 共用）
│   ├── core/                 # 公共基础
│   │   ├── proto.h           # 协议 v4（握手 + 连接授权 + 控制包/编码枚举）
│   │   ├── auth.cpp/.h       # SHA-256/HMAC/PBKDF2、密码记录、会话令牌、失败节流
│   │   ├── config.cpp/.h     # GUI 设置与设备标识持久化（config.ini / device.id）
│   │   └── history.cpp/.h    # 连接历史（history.ini，按接收端设备 ID 归并）
│   ├── net/                  # 发现与附加网络服务
│   │   ├── discover.cpp/.h   # SSDP 发现引擎
│   │   └── ports.cpp/.h      # 远程端口检查服务（17083）
│   ├── capture/              # 采集与虚拟显示器
│   │   ├── capture_dda.cpp/.h # Windows DXGI Desktop Duplication 采集
│   │   └── vdd.cpp/.h        # Windows 虚拟显示器生命周期（MttVDD，sender + GUI 共用）
│   ├── codec/                # 编解码
│   │   └── codec.cpp/.h      # FFmpeg 编解码（H.264/H.265/AV1，sender + receiver）
│   ├── kvm/                  # 拼接（软件 KVM）
│   │   ├── kvm.cpp/.h        # Windows 控制端（钩子 + Raw Input + SendInput）
│   │   ├── kvm_core.cpp/.h   # 拼接公共层：socket/时间/授权/心跳
│   │   ├── kvm_target.cpp/.h # 17084 监听、接收策略与会话循环（平台无关）
│   │   ├── kvm_event_queue.h # 控制端事件队列
│   │   ├── kvm_x11.cpp       # Linux/X11 被控端后端（XTest 注入）
│   │   ├── kvm_x11_ctl.cpp   # Linux/X11 控制端（XInput2 + 抓取）
│   │   ├── kvm_ghost_x11.cpp/.h # Linux/X11 拖拽幽灵
│   │   └── kvm_stub.cpp      # 其他平台的空实现
│   ├── transfer/             # 文件与剪切板传输
│   │   ├── drop.cpp/.h       # 拼接边缘拖拽文件通道（17085 / 反向 17087）
│   │   ├── dropshell.cpp/.h  # Windows Shell 落点与 stitchcap 管道
│   │   ├── stitchcap.cpp     # 边缘拖拽捕获辅助进程（单独产出 bin/stitchcap）
│   │   ├── filexfer.cpp/.h   # 独立双向文件传输（17086）
│   │   └── clipboard.cpp/.h  # 剪切板同步（17088）
│   ├── update/               # 更新与签名
│   │   ├── update.cpp/.h     # 更新检查 + 应用内下载安装（GUI 专用）
│   │   ├── update_manifest.cpp/.h # 更新清单解析
│   │   ├── update_signature.cpp/.h # Ed25519 验签
│   │   ├── update_pubkey.h   # 编译期固定的公钥
│   │   ├── tweetnacl.c/.h    # 内置 TweetNaCl（公有领域）
│   │   ├── tweetnacl_random.cpp # 平台 CSPRNG 适配（RtlGenRandom / getrandom）
│   │   └── upd_sign.cpp      # 维护者签名工具（make sign-tool，不随包分发）
│   └── ui/                   # GUI 组件
│       ├── theme.cpp/.h      # 亮/暗色主题
│       ├── tray.cpp/.h       # Windows 托盘图标 + 单实例（其他平台为空实现）
│       └── logo_icon.h       # 内嵌窗口图标
├── bin/                      # 可执行程序 + 运行时 DLL（构建输出）
├── scripts/                  # Windows 便捷启动脚本
├── docs/                     # 中英文使用文档（docs/README.md 为索引，含截图）
├── installer/                # Inno Setup 打包脚本（Mivara.iss）
├── vdd/                      # 虚拟显示器驱动（MttVDD 签名驱动 + 安装脚本）
├── winget/                   # winget-pkgs 上架清单（每次发布更新）
├── test/                     # 本地测试 / 诊断代码（不入库）
└── build/                    # 目标文件
```

## 可执行程序

| 程序 | 职责 |
|------|------|
| `app` | 图形启动器：左侧导航（主页/设置）、连接设备入口、主页可展开的接收状态与连接历史、SSDP 搜索、设备列表（投屏/扩展/拼接/文件）、手动 IP、授权弹窗、可选独立窗口的双栏文件传输页（多选、传输队列、新建文件夹、路径输入、隐藏项）、托盘与单实例、运行时调参 |
| `sender` | 采集画面（GDI/X11/CoreGraphics），协商模式，推流；扩展模式下经 vdd 模块管理虚拟显示器的激活与定位；`--mode stitch` 时改为运行拼接控制器（kvm 模块），不采集画面 |
| `receiver` | SSDP 广播，全屏渲染，承载端口检查、拼接输入与独立文件传输附加服务 |

## 网络端口

| 端口 | 协议 | 用途 |
|------|------|------|
| 11900 | UDP 多播 | SSDP 发现（M-SEARCH / NOTIFY） |
| 17081 | TCP | 视频帧流 |
| 17083 | TCP | 远程端口检查服务（需会话令牌） |
| 17084 | TCP | 拼接（软件 KVM）键鼠输入通道（与 17081 同一接收策略） |
| 17085 | TCP | 拼接文件投放（可选，默认开启；由当前拼接会话的一次性令牌把关，仅复制） |
| 17086 | TCP | 独立双向文件传输 v2（可选，默认开启；同一接收策略 + 独立授权用途与单客户端槽；支持上传/下载、新建文件夹、设备名上报） |
| 17087 | TCP | 拼接文件投放的反向监听（被控端 → 控制端；随拼接文件投放默认开启；使用控制端会话令牌） |
| 17088 | TCP | 剪切板同步（可选，默认开启；只接受当前投屏/扩展/拼接会话的对端源地址；双向，文本 / 图片 / 普通文件，明文） |

除 17087 外，表中端口都在接收端放行；17087 是控制器（发送端）侧的反向监听，需在控制端放行。防火墙规则与网络要求见 [网络与防火墙](network.md)。17083 不再是「无需认证」的服务：它只接受本次已授权 17081 会话下发的 32 字节令牌，会话结束即失效。

新装默认（`config.ini` 缺少对应键时同样生效）：连接授权为**允许任意连接**；开机自启动（仅 Windows；其他平台启动时清零，开关显示为关）与「自动开启接收」均为开；「允许对端发送文件」「拖拽到边缘发送文件」、独立文件传输（17086）与「连接时同步剪切板」（17088）也均为开。17085 随拼接文件投放默认开启，17087 随其启用。「允许任意连接」会向接入方下发本次会话令牌，17083（端口检查，可结束进程）也随之对其开放。因此默认配置下，同一局域网内任何能访问 17081/17084/17086/17085/17087 的设备都能接入，可投屏、注入键鼠、浏览/上传/下载文件，拼接时还能向本机写文件；17088 只接受已授权会话的对端地址，不会单独扩大准入。**画面、剪切板文本与文件内容均不加密**。在不可信网络请改为「仅允许密码连接」或「每次手动授权」。只有 `auth_mode` 的未知/损坏值例外：仍回退为每次手动授权（fail closed）。

## 工作原理

一次完整会话依次经过：发现（或直连）→ 握手 → 扩展模式下激活虚拟显示器 → 帧流传输 → 会话收尾拆除。以下按这个顺序展开。

### 1 — 发现（SSDP）

```
接收端  →  加入 239.255.255.250:11900，周期 NOTIFY 广播，监听 M-SEARCH
发送端  →  每块网卡发送 M-SEARCH，统一监听应答；GUI 首台即显示，后续增量加入
```

- 所有网卡以非阻塞 socket 同时等待，按 100 ms 间隔重传三轮；5 秒是整次搜索的总上限，不再按网卡或收包次数累计超时，取消也会中断等待
- 每块网卡发送多播、255.255.255.255 广播及本接口的定向广播；应答按**数据包源地址 + 端口**先去重，不再为每条重复应答串行探测 TCP，实际连接时再验证
- 接收端应答的 LOCATION 使用与请求方**同子网**的网卡 IP

若网络策略连广播也拦截，可使用直连模式：

```
bin/sender 192.168.1.105        # 跳过发现，直接连接 17081
bin/sender 192.168.1.105 17081   # 也可指定端口
bin/sender 192.168.1.105 --mode extend    # 非交互：直接指定 mirror / extend（GUI 使用）
bin/sender 192.168.1.105 --mode stitch    # 拼接：只连 17084 键鼠通道，不传视频（GUI 使用）
```

更多网络细节（多播、子网与防火墙）见 [网络与防火墙](network.md)。

### 2 — 扩展握手

选定接收端与显示模式后，**扩展模式**先发送一个 `width = height = 0` 的 `HsRequestV2` 探测包：接收端在 `HsResponseV2.recv_width / recv_height` 中返回当前显示分辨率，`status = 3`（尺寸错误），随后在创建 SDL 窗口、打开解码器之前关闭连接——不会闪窗。发送端据此在启动虚拟显示器前确定目标尺寸。这是既有协议的合法请求，协议版本不变。

随后发送端连接 TCP 17081 交换正式握手包（协议 v4，全部为网络字节序）：

```
发送端 → 接收端   HsRequestV2（48 字节，uint32 x 12）
  magic          0x54564853 ('TVHS')
  version        4
  width, height  采集尺寸（缩放由编码器内部完成）
  fps            目标帧率
  mode           0=镜像  1=扩展
  codec          0=原始 1=保留 2=H.264 3=H.265 4=AV1
  codec_flags    bit0=希望硬件编码
  bitrate_kbps   0=质量（CRF）模式
  quality        0..51（CRF 类；0xFFFFFFFF = 编码器默认哨兵，保留未用）
  gop_frames     IDR 间隔（0=默认 2*fps）
  reserved       0

接收端 → 发送端   HsAuthStart（64 字节；所有策略都会发送）
  magic          0x54564841 ('TVHA')  version 2
  mode           0=任意 1=密码 2=手动授权
  kdf_iter       PBKDF2 迭代次数（仅密码模式有效）
  salt[16]       密码 KDF 盐（仅密码模式有效）
  nonce[32]      每次连接重新生成

发送端 → 接收端   HsRequestExtV3（48 字节）
  magic          0x54564858 ('TVHX')  version 2
  device[32]     发送端主机名（手动授权弹窗显示）
  flags, reserved

发送端 → 接收端   HsAuthProof（40 字节；仅密码模式）
  magic 0x54564841  version 2  proof[32]

接收端 → 发送端   HsResponseV2（36 字节）
  magic, version, recv_width, recv_height
  status         0=OK 1=版本 2=编码 3=尺寸 4=解码器 5=旧协议
                 6=忙 7=密码/节流 8=授权超时 9=被拒绝 10=接收端授权配置损坏
  codec          接受的编码
  codec_flags, reserved[2]

接收端 → 发送端   HsResponseExtV3（60 字节；仅 status=OK）
  magic 0x54564852 ('TVHR')  version 2  token[32]  flags  device_id[16]
```

`device_id` 是接收端保存在配置目录 `device.id` 中的 16 字节随机安装标识（全 0 表示不可用），与 `config.ini` 分开存放；发送端的“最近连接”按它归并同一条目并在每次连接时更新 IP/端口，因此换 Wi-Fi 或 DHCP 导致 IP 变化不会新增记录。它不是认证凭据，除历史分组外还作为每接收端偏好的键：`stitch_side.ini` 中的拼接方向与 `extend_pos.ini` 中的扩展摆放位置；也不读取任何硬件序列号。

授权在**接收端**强制执行：密码只以本地 PBKDF2 记录形式存在，证明按用途分离：

```
purpose_key = HMAC-SHA256(PBKDF2(fold(密码), salt, iter), "Mivara/v1/auth-key" ‖ purpose)
proof       = HMAC-SHA256(purpose_key, "Mivara/v1/auth-proof" ‖ purpose
                          ‖ nonce ‖ HsRequestV2 ‖ HsRequestExtV3)
```

17081 的 `purpose=1`、17084 的 `purpose=2`、17086 的 `purpose=3`，因此各端口的录制证明不能互换。`fold` 只处理 ASCII
字母（A–Z 折叠为 a–z，其余字节不变，不受 locale 影响），因此密码不区分大小写；建立记录、
17081 发送端与 17084 拼接端必须在 PBKDF2 前使用同一折叠规则，接收端只保存记录、不做折叠。
新设置的密码使用 300000 次 PBKDF2 迭代（旧记录保留原迭代次数）。密码本身从不上网；`token` 是本次会话的
32 字节随机令牌，17083 在**每个请求前**都要重新校验它。手动授权由接收端弹窗决定
（默认拒绝，30 秒超时，同一时刻只有一个授权请求；另一个设备收到「忙」）。17081 与 17084
共享同一个活动会话槽：任一端已有会话时，另一端的连接收到「忙」。所有策略都会先收到
`HsAuthStart`（任意连接/手动模式下 salt 与 iter 为空）；密码记录缺失或损坏时
回 `status=10`，绝不降级为任意连接。

> 用途分离与更高的迭代次数只能降低跨端口重放和原始记录被直接当密钥使用的风险，**不能**
> 消除离线猜测或 `config.ini` 泄露等价于凭据这两项残余风险；详见 [SECURITY.md](../../SECURITY.md)。

两端必须为同一版本。旧版（v2 的 48/36 字节握手）会在授权之前收到 `status=1`，不会被当成可绕过授权的客户端。接收端先读满 48 字节 `HsRequestV2` 再校验 magic，只有完整帧的 magic 不是 `TVHS` 时才报 legacy peer（给出明确报错，不黑屏）；只发旧版 16 字节握手后等待的对端会按读取超时/残缺帧处理，不会得到 legacy peer 报错。发送端读取接收端首个 4 字节 magic 来区分 `TVHS` 应答与 `TVHA` 质询。

### 3 — 虚拟显示器生命周期（扩展模式）

```
选择扩展模式
  → vddStartup()：
      保存当前非 MTT 显示路径、源、复制组与模式基线
      → 启用 Root\MttVDD 设备（若被禁用；SetupAPI，需管理员）
      → 驱动仅启动时读取 vdd_settings.xml（路径取 VDDPATH，安装脚本
        在缺失时指向 System32\drivers\UMDF）；目标尺寸缺失时默认追加
        精确模式（`vdd_mode_write=never` 可关闭；先备份 .mivara.bak，
        回读校验），必要时重启设备一次；追加项带标记，接近 IddCx 模式
        上限时淘汰最早追加的尺寸
      → 移除驱动自动建立的 MTT 复制路径，恢复原有显示布局
      → 从实际 CCD 路径选择未占用的源并分配独立复制组
      → 定位到该接收端记住的位置（默认现有桌面右侧，按设备 ID 记住方向 / 间距 / 偏移，
        无记录时用 extend.pos 默认值）；优先使用接收端分辨率，否则用最接近的比例
      → 回读独立拓扑、实际 GDI 设备名与原布局，再锁定采集源
  → 握手、推流（窗口/鼠标可穿越到虚拟屏）
  → 会话结束 / Ctrl+C / 断开连接 / 关闭控制台窗口
  → vddShutdown()：按接收端设备 ID 记住当前位置 + 仅拆除 MTT 路径 + 禁用 Root\MttVDD 设备 + 恢复原布局
      → 虚拟屏从「设置 → 屏幕」彻底消失（不是仅从桌面分离）
```

实现于 `src/capture/vdd.cpp` / `src/capture/vdd.h`（sender 与 GUI 共用），基于
Windows CCD API（`QueryDisplayConfig` / `SetDisplayConfig`）、
`ChangeDisplaySettingsEx` 与 SetupAPI 设备启停（`DIF_PROPERTYCHANGE`）。
启用驱动时，Windows 可能自动把 MTT 屏幕复制到物理显示源；这并不等于独立扩展。代码从真实 CCD 路径分配未占用的源与独立复制组，不使用全局 `SDC_TOPOLOGY_EXTEND`，也不把物理屏与 MTT 的复制拓扑当成采集目标。分辨率和位置设置后必须回读确认，正常停止保留当时的非 MTT 布局，启动失败则恢复启动前基线；这些临时布局不写入显示配置数据库。

> 注意：仅做 CCD 分离是不够的——PnP 显示设备仍会出现在「设置 → 屏幕」里并可被
> 扩展。所以每次会话结束会**禁用设备**（整个 IddCx/UMDF 栈下线），下次扩展会话
> 开始时自动重新启用。按硬件 ID `Root\MttVDD` 精确匹配，不影响其它厂商的虚拟
> 显示适配器。

驱动的安装步骤与分辨率配置见 [虚拟显示器驱动](virtual-display.md)。

**虚拟显示器不会残留**——所有退出路径都会拆除并禁用它：

| 退出路径 | 处理方式 |
|----------|----------|
| 正常结束 / 对端断开 / 发送失败 | `main` 收尾时 `vddShutdown()` |
| Ctrl+C | 优雅退出，同样走收尾 |
| 关闭 sender 控制台窗口（X） | 在 `CTRL_CLOSE_EVENT` 处理函数内直接拆除 |
| 进程 `exit()` | `atexit(vddShutdown)` 兜底 |
| GUI「停止推流」 | 通过 stdin 发送 `STOP|mivara` 优雅停止（最长等 8 秒）；无管道的可见控制台使用 Ctrl+Break，若被强杀则 GUI 调 `vddForceDetach()` 兜底 |

推流握手阶段的套接字是阻塞的，单次发送超时为 2 秒；进入推流后套接字切换为非阻塞：`send` 返回实际接受的字节数，缓冲区满时用 `select` 等待可写，因此重试不会重复发送已排队的字节。连续 12 秒没有任何发送进展才结束会话。这样 Wi-Fi 漫游、信道扫描或短时拥塞不会把正常会话拆掉，而对端真正断开或假死时仍能在有限时间内收尾并拆除虚拟显示器。接收端 10 秒读超时相应放宽到 30 秒，作为兜底（发送端的容忍上限必须始终低于它）。

### 4 — 帧流

```
发送端   →  采集画面（扩展模式=虚拟屏；镜像=主屏）
        →  将鼠标光标绘制进帧（GetCursorInfo + DrawIconEx）
        →  按协商编码处理：
             H.264/H.265/AV1  → FFmpeg 编码（硬件优先，低延迟调优）→ 发送访问单元
             原始             → 直接发送 RGB24
        →  发送 [uint32 帧长][帧数据]

接收端   →  读帧头、读帧体
        →  编码流 → FFmpeg 解码 → YUV/NV12 纹理渲染
        →  原始帧 → RGB24 纹理
        →  按采集尺寸等比适配到窗口，居中留黑边（绝不拉伸）
        →  SDL_UpdateTexture/YUVTexture → RenderCopy → RenderPresent
```

Windows 采集优先使用 **DXGI Desktop Duplication**（`src/capture/capture_dda.cpp`）：直接从合成器取帧并复制到 staging 纹理，光标由采集端自行合成，因此一次采集只需约 2–6 ms，不再等待垂直周期；打开复制会话时先用一次 GDI 回读填充初始背景，避免静止桌面只有空帧时黑屏。GDI（`GetDC(NULL)` + `BitBlt`）作为自动回退，实测其回读固定耗时约 17–33 ms 且与请求面积无关。硬件编码（NV12）时，编码流把复制得到的 BGRA 直接交给 swscale（`encodeBGRA`），省去每帧的 BGR24 打包；软件编码（YUV420P）与 RAW 仍走打包后的 BGR24/RGB24，因为 swscale 的 BGRA→YUV420P 内核与 BGR24 最多相差 29 级。采集目标桌面与“位于采集输出内”的光标都未变化时不编码、不发送，只每 500 毫秒发送一个接收端会忽略的控制包以保活；`ACCESS_LOST` 或首次打开失败后按 2→60 秒指数退避重试复制。接收端保留垂直同步，如果后续字节已经到达，会有界地跳过旧画面的纹理上传与呈现来追赶最新帧，但编码流仍逐 AU 解码，不丢参考帧。`MIVARA_CAPTURE=gdi` 可强制回退 GDI 做对比。

控制包：`0xFFFFFFFF` + `ctrl_type` + 负载。`CTRL_RESIZE`（扩展模式分辨率变化）与 `CTRL_RECONFIG`（运行时参数变化）都携带完整 `HsRequestV2`，接收端据此重建解码器并跳到下一个关键帧。

各编码的实际带宽占用见 [性能](performance.md)。

### 5 — 附加服务

- **端口检查（17083）**：LIST_TCP / LIST_UDP / LIST_ALL / GET_PORT / KILL_PORT。端口数据按平台原生采集：Linux 读 `/proc/net/*` + inode→PID 映射；macOS 调 `lsof`；Windows 用 `GetExtendedTcpTable`/`GetExtendedUdpTable` + `CreateToolhelp32Snapshot`。

> 安全说明：17083 需要本次已授权 17081 会话的 32 字节令牌：连接时出示一次，并在**每个请求前**重新校验（包括端口列举与结束进程之前）。会话结束即清空令牌，因此已建立的旁路连接会在下一次请求时失效，携带旧令牌的新连接会被拒绝。它仍**不加密**，能窃听链路的设备仍可读取查询结果或终止进程的请求，因此请只在可信局域网内使用。

### 6 — 拼接通道（软件 KVM，17084）

拼接**不是显示模式**：两端都保留自己的物理显示器和桌面，只有键盘/鼠标事件经 TCP 17084 传输，因此完全不走采集、编码、虚拟显示器与 17081 视频协议（`HsRequestV2.mode` 仍只有 0/1，拼接值不会出现在 17081 上）。公共层在 `src/kvm/kvm_core.cpp`（socket/时间/授权/心跳）与 `src/kvm/kvm_target.cpp`（17084 监听、接收策略、会话循环）；`src/kvm/kvm.cpp` 是 Windows 控制端与 Windows 目标后端，`src/kvm/kvm_x11.cpp` 是 Linux/X11 目标后端，`src/kvm/kvm_x11_ctl.cpp` 是 Linux/X11 控制端，`src/kvm/kvm_stub.cpp` 覆盖其他平台。

**握手（全部为网络字节序的 `uint32`）**

```
控制器 → 目标   KvmHello（16 字节：magic 'MVK1'、版本 3、保留；reserved[0] = 对方所在侧）

之后按接收端的「接收与安全」策略分支：

  open     目标 → 控制器   KvmReply（48 字节：magic、版本、状态、目标虚拟桌面 x/y/w/h、保留、device_id[16]）

  password / manual
           目标 → 控制器   HsAuthStart（64 字节，与 17081 共用）
           控制器 → 目标   HsRequestExtV3（48 字节，含发送端主机名）
           控制器 → 目标   HsAuthProof（40 字节，仅密码模式）
           目标 → 控制器   HsResponseV2（36 字节，状态见下）
           目标 → 控制器   KvmReply（48 字节，仅 HS_OK，后接事件流）

控制器 → 目标   KvmEvent（16 字节：type、a、b、c）× N
```

`KvmReply` 状态：`0`=同意，`1`=版本不符，`2`=对方拒绝，`3`=占用。`HsResponseV2` 状态沿用 17081（`0`=OK、`7`=密码错误/节流、`8`=授权超时、`9`=被拒绝、`10`=对方密码记录损坏）。事件类型：`1`=移动（目标虚拟桌面坐标）、`2`=按键（1/2/3/4/5，b=按下）、`3`=滚轮（a=有符号增量，b=是否横向）、`4`=键盘（a=按下，b=VK，c=扫描码 | 扩展位<<16）、`5`=全部释放。

授权证明绑定本次连接并使用拼接用途（`purpose=2`）：`HMAC-SHA256(purpose_key, "Mivara/v1/auth-proof" ‖ 2 ‖ nonce ‖ KvmHello ‖ HsRequestExtV3)`，nonce 每次新生成，因此录制下来的应答无法重放。17081 与 17084 共享同一个活动会话槽：任一端已有会话时，另一端的连接在授权前就会收到 `HS_ERR_BUSY`。手动授权在两个端口间串行；只有明确拒绝才写 60 秒冷却，超时、对端断开或弹窗失败都会立即释放。hello / identity / proof 分别为 3 / 10 / 125 秒（与控制器 120 秒的密码输入时限对齐），总预算 140 秒，未完成的握手不会长期占住端口。控制器读取回复的前 4 字节区分三种情况（`MVK1` = 直接应答、`TVHA` = 授权挑战、`TVHS` = 授权前的拒绝）；版本 1 的旧控制器会收到 `KVM_ERR_VERSION`，无法绕过策略。`KvmHello.reserved[0]` 携带**控制器视角下目标的所在侧**（1=左、2=右、3=上、4=下；0 或其他值＝未指定，按右侧处理），仅用于让授权弹窗写清进入边。方向本身完全是控制器侧状态——目标只注入收到的绝对坐标，因此会话中切换方向不需要任何协议消息。

**控制器侧（sender --mode stitch）**

- 低层钩子 `WH_MOUSE_LL` / `WH_KEYBOARD_LL` 捕获本机键鼠；钩子回调**绝不做网络 I/O**（超过系统 `LowLevelHooksTimeout` 会被静默卸载），只把事件压入无锁 SPSC 环形队列，由独立线程发送。
- 光标被系统钳制在虚拟桌面边缘时，钩子的坐标不再变化；因此用 `RIDEV_INPUTSINK` Raw Input 的设备增量判断"继续朝所选方向推"并驱动远端光标。越过所选边缘 3 像素即进入远程状态，本地输入被吞掉；朝其他方向移动会清零累计值。
- 远程时把对方光标移出**进入时那条边**，或按 `Ctrl+Alt+Shift+Q`，即交还控制；进入/离开时重新同步物理按住的修饰键与鼠标键，避免对端卡键。四条边的对应关系：右侧→本机右缘出、对方左缘入/出；左侧→本机左缘出、对方右缘入/出；上方→本机上缘出、对方下缘入/出；下方→本机下缘出、对方上缘入/出。
- 方向由 `--stitch-side left|right|top|bottom` 指定（默认 `right`）；GUI 启动时按被控端记忆的方向传入（`stitch_side.ini` 先按设备 ID、再按保存的地址回退，未记录时用 `config.ini` 的 `stitch_side`），不再弹窗询问。会话中切换方向走 GUI→sender 的 stdin 行 `STITCH|side=…`：stdin 线程调用 `kvmSetControllerSide()` 排队，消息循环在 50 ms 定时器里应用——若此刻正在控制对方，会先交还并释放按键，再挂上新边；切换结果按设备 ID 写回该被控端的记录。`event=start` 同时带回设备 ID 与当前方向，若设备已有记忆方向但与启动方向不同（例如换 IP 后从发现列表首次连接），GUI 会自动再发一次 `STITCH|side=…` 校正。
- 连接失败、握手失败、对方拒绝都会输出对应 `STAT|event=error`；事件状态变化输出 `STAT|event=stitch|state=local|remote|waiting|…|side=…`，GUI 的主页拼接卡片据此显示当前方向并提供四个切换选项（投屏、扩展、拼接都在主页，没有单独的会话页）。已建立的会话因网卡切换/对端重启/Wi-Fi 漫游丢失连接时不会结束会话：`kvmRunControllerResilient` 以 1/2/4/8/16/30 秒退避自动重连，期间输出 `state=reconnecting|reason=…|err=…|retry=…|delay_ms=…`，GUI 保持该卡片和「停止拼接」按钮；断线期间的 `STITCH|side=…` 会应用到下一次连接。首次连接失败（拒绝连接、对方忙、授权拒绝）仍按原样报错，不进入重试。
- Linux/X11 控制端（`kvm_x11_ctl.cpp`）：XInput2 raw events 提供相对位移；进入远程时用 `XGrabKeyboard` 吞键并改用其 KeyPress/KeyRelease 事件转发（活动键盘抓取会抑制 raw key），鼠标键用 `XGrabButton` 被动抓取（活动 `XGrabPointer` 会抑制 raw motion，因此不用）；进入前用 XTest 释放本机已按下的键/鼠标键并回放给对端，离开时发 `RELEASE_ALL` 并把本机光标 warp 回边缘；XFixes 隐藏本机光标，Ctrl+Alt+Shift+Q 同样生效。Wayland 原生会话不支持。

**目标侧（receiver 的 17084 服务）**

- 独立线程监听 17084，与视频监听互不影响；空闲与会话中都会轮询停止标志，所有退出路径都会 join。
- 会话在独立线程中执行，监听线程始终保持响应：会话进行中第二个控制端会立即收到 `KVM_ERR_BUSY`（先读取其 hello 再回复，避免关闭未读完的连接触发 RST）。控制器 drain 线程同时检查 EOF/错误，不让对端退出在空闲时无限漏检。两端以 `KvmHello.reserved[1]` / `KvmReply.reserved` 的 `KVM_FEATURE_HEARTBEAT` 协商心跳；都支持时每 3 秒双向 PING/PONG，9 秒未收到数据即断开并释放按键。两端还会识别本机休眠/卡顿造成的时钟跳变（循环间隔超过 3 秒时重置接收计时），避免笔记本唤醒被误判成对端失联。旧端不协商心跳，回退为 TCP 保活（空闲 15 s、间隔 3 s）。会话结束会在对端日志中写入稳定原因（`peer_closed`/`heartbeat_timeout`/`recv_error|send_error` 等），控制器侧由 `kvmRunControllerResilient` 自动重连。本地停止先 `shutdown` 唤醒发送，目标收到 EOF 后释放输入，不再重复阻塞发送。
- 收到合法 `KvmHello` 后**先执行接收策略**（不再单独弹一次「拼接确认」）：`open` 直接放行；`password` 校验 HMAC 证明（失败按来源节流）；`manual` 复用 17081 的审批流程——GUI 模式下由 app 弹窗（显示设备名、IP 与「请求：拼接控制」，默认拒绝，30 秒超时，重复请求合并），单独运行 `bin/receiver` 时回退为置顶原生确认框（默认「否」，30 秒自动拒绝，进程退出时自动关闭，等待期间 `select` 连接以便控制端断开时立即释放）。授权通过后才返回目标虚拟桌面尺寸并开始注入；明确拒绝后 60 秒内同一来源直接拒绝。密码记录缺失或损坏时回 `HS_ERR_AUTH_CONFIG`（状态 10），绝不降级为任意连接。版本 1 的控制端收到 `KVM_ERR_VERSION`。
- 事件注入按平台后端执行：Windows 用 `SendInput`（鼠标为绝对坐标 + `MOUSEEVENTF_VIRTUALDESK`，0..65535 归一化；键盘优先用扫描码 `KEYEVENTF_SCANCODE`，必要时加扩展位）；Linux/X11 用 XTest（`XTestFakeMotionEvent`/`FakeButtonEvent`/`FakeKeyEvent`，运行时 `dlopen("libXtst.so.6")`，扫描码映射到 evdev 后取 X keycode = evdev + 8，E0 扩展键查表）。会话结束、断开或进程正常退出都会对已按下的每个键/鼠标键发送一次释放（进程被强制终止时来不及执行，这是 GUI 默认隐藏控制台启动下「停止接收」的已知限制）。
- 注入在会话线程内串行执行；`SendInput` 不能跨 UIPI 注入**更高**完整性级别的窗口，也不会作用于安全桌面（因此无法模拟 Ctrl+Alt+Del）。单独运行的 `receiver` 是普通权限，管理员窗口收不到拼接输入；经 GUI 启动的接收端继承 GUI 的管理员权限，因此可以输入到管理员窗口。

> 安全提示：17084 与 17081 使用同一授权策略（任意 / 密码 / 手动），新装默认为**允许任意连接**；通道**没有加密**——授权只决定谁能接入，不保护键鼠事件内容。请只在可信局域网内使用，不可信网络请改为「仅允许密码连接」或「每次手动授权」。

### 7 — 拼接文件投放（17085，可选）

文件投放是拼接会话的伴随通道，**不是新的显示模式，也不是新的会话**：它不占用 17081/17084 的活动会话槽，不额外弹授权框，默认在两端开启（仍可关闭）。Windows 用 `stitchcap.exe` + OLE 捕获/落点，Linux/X11 用共享边 XDND 窗口 + 临时 XDND 源实现同样的语义（见下）。Windows 控制器开启 `--file-drop 1` 且 Medium 完整性的 `stitchcap.exe` 就绪时，在 `KvmHello.reserved[1]` 置 `KVM_FEATURE_FILE_DROP`；接收端仅在 `file_drop_accept=1`、17085 监听正常且授权成功时回显该位，并在 `KvmReply` 之后发送「1 个标记 + 8 个固定 `KvmEvent`」承载 32 字节一次性令牌。控制器在启动 `drainLoop()` 之前按固定长度读完，因此 16 字节事件流不会失步。17085 是独立 TCP 服务：`DropHello` 携带令牌、传输 id、松手坐标与数量/字节上限；之后是 manifest、分块、逐文件 SHA-256 与结果帧。Windows 接收端把文件写入 `%LOCALAPPDATA%\Mivara\Drop\<pid>\<transfer>-<tick>-<seq>`，校验通过后复制到松手位置所在的资源管理器/桌面文件夹；只复制，绝不覆盖、移动或删除源文件。17085/17087 监听启动时调用清理，只移除当前进程自身的残留与属主 PID 已死亡的子树，保留其他仍在运行的 Mivara 进程（如接收端与控制器）的暂存；旧版无 PID 的目录仅在确认过期时清理（Windows 超过 24 小时，POSIX 属主 PID 已死亡）。发送端的边缘捕获由 `stitchcap.exe` 完成：它是 asInvoker 进程（用 shell 令牌启动，Medium 完整性），在共享边放一条 3 像素置顶窗口，`DragEnter` 读取 `CF_HDROP` 后经一对单向命名管道上报；`DragEnter`/`DragOver` 返回 `DROPEFFECT_COPY`、`Drop` 返回 `DROPEFFECT_NONE`，因此本机不会发生复制。COPY 是必需的：若拖拽过程中返回 NONE，OLE 松开鼠标时根本不会调用 `Drop`，而是调用会清空捕获的 `DragLeave`。`DragEnter` 上报与边缘穿越之间存在异步竞态：控制器在跨屏时若还没拿到路径，会先不向对端补发按住的左键，并在 200 毫秒宽限期内继续轮询助手；拿到路径就按文件拖拽处理。宽限期内的松手不会当场判定：先等满 200 毫秒；若助手已经宣布拖拽但路径列表仍在生成（例如云文件/虚拟文件的 `CF_HDROP` 渲染较慢），再最多等 2 秒。路径到达就按松手时快照的坐标发起复制；只有完全没有拖拽通知的普通点击才补成点击，取消的拖拽不会被当成复制。Medium 是硬要求：High 窗口收不到 Medium Explorer 的 OLE drop（UIPI）。

**Linux/X11 侧**：控制端不使用 `stitchcap.exe`。`kvm_x11_ctl.cpp` 在共享边创建一条 3 像素、override-redirect 的 InputOnly 窗口并声明 `XdndAware`（版本 5），接管本地拖拽的 `text/uri-list`；文件名/数量通过 `KVM_EV_DRAG_INFO`/`KVM_EV_DRAG_TEXT` 通知对端，对端用共享的 `KvmGhostX11` 在光标旁绘制卡片；源端发送 Windows Explorer 真实拖拽图（`DRAG_IMAGE_*`）时优先显示，有合成器用 ARGB，否则合成到不透明卡片。松手时控制端用 17085 发送，`DropHello.x/y` 取最近一次远端光标位置，所以建议先在对端把光标移到目标文件夹，再回本机拖文件。Linux 被控端的 17085 实现（`drop.cpp` 的 POSIX 分支）把文件写入 `$XDG_CACHE_HOME/mivara/drop/<pid>/<8hex-transfer>-<pid>`（监听启动时按上述规则清理），校验 SHA-256 后，若松手点非 (0,0) 且落在声明 `XdndAware` 的已知文件管理器窗口上（按 `WM_CLASS` 识别 Nautilus、Dolphin、Thunar、PCManFM、Nemo、Caja 等文件管理器，以及 KDE Plasma/Xfce 桌面；终端、编辑器等窗口会被忽略），就以临时 XDND 源身份把 staging 中的顶层项作为 `text/uri-list` 投给该窗口，等 `XdndFinished` 成功后才算完成（`fallback=0`）；没有窗口接受、或正向控制端尚未在对端移动过光标（0,0）时，复制到默认目录 `$XDG_DOWNLOAD_DIR/Mivara`（未设置时为 `~/Downloads/Mivara`，可用 `MIVARA_DROP_DIR` 覆盖），并报告 `fallback=1`；反向传输由接收控制端在松手时用自己的光标解析落点，规则相同。跨系统同样成立：Windows 控制端发来的松手点是有效坐标时走 XDND，Linux 控制端拖出的文件由 Windows 被控端按 OLE 处理。**反向（被控端 → 控制端）**：控制端在「允许对端发送文件」开启时于 `KvmHello.reserved[1]` 通告 `KVM_FEATURE_REVERSE_DROP` 并在高 16 位携带 17087 端口；收到对端回显后，用自己的会话令牌启动第二个 `dropServiceRun` 于 17087。Linux 被控端在「拖拽到边缘发送文件」开启时，由 `sessionBegin` 在**面向控制端的边缘**（`grant.side` 的反向）放一条 3 px `XdndAware` 条带；本地拖拽进入时发送 `KVM_EV_RDRAG` 与文件名/数量帧，松手时用 `dropSendFiles(DROP_FLAG_REVERSE)` 把本地文件发到控制端的 17087。控制端收到 RDRAG 后，用户继续把远端光标推过边缘时调用 `leaveRemote(keepHeldInput=true)`：不释放对端注入的按键、返回本机并显示 `KvmGhostX11` 卡片/真实拖拽图；本机松手通过主动指针抓取或按钮轮询捕获，转发 UP 完成对端 drop，并用本机光标位置解析 17087 反向落点（XDND/默认目录）。Windows 目标端沿用 stitchcap/OLE 与同一 17087 协议；Linux 目标端与 Windows/Linux 控制端均兼容。Wayland 没有通用的屏幕边缘拖放，明确不支持。

### 8 — 独立双向文件传输（17086，可选）

文件传输页不经过 17084/17085，也不要求活动投屏或拼接会话。`app` 内的 `ftClient*` 后台线程连接接收端 `ftServiceRun`，`file_transfer_accept=1` 是独立于文件投放的开关且默认开启（可关闭）；仍执行任意 / 密码 / 手动授权（新装默认为允许任意连接），密码证明使用 `purpose=3` 并绑定文件握手与设备身份。17086 使用自己的单客户端槽，可与视频/拼接并存，开关在每个请求前重新检查。文件传输客户端只接受数字 IP 字面量（`AI_NUMERICHOST`/`AI_NUMERICSERV`），不解析主机名；服务端仍只监听 IPv4，因此 Stop/退出不会被同步 DNS 查询卡住。

协议为 v2，两端必须同一构建。握手为 16 字节 `MVF1` hello/reply；非任意模式复用标准挑战、身份、密码证明与 `HsResponseV2`，授权成功后再发送文件 reply。随后服务端**无条件发送一帧 INFO**（设备名，≤31 字节），客户端在两条握手成功路径之后、发出 READY 之前读取它，缺失或损坏按协议错误断开。后续 16 字节帧包含 magic、版本、类型、网络序载荷长度与保留字段，载荷上限 4 MiB。HOME/ROOTS/LIST 负责目录浏览，LIST 目录项为 `flags(u8: bit0 目录, bit1 隐藏) + 名称 + size(u64) + mtime(u64)`；PUT_BEGIN/GET 开始上传或下载；MKDIR（父目录 + 单组件名称）在对端当前目录创建一个文件夹并返回最终路径；DATA 以 64 KiB 分块，END 携带 SHA-256，RESULT 报告状态，ABORT 清理临时文件。路径使用长度前缀 UTF-8，不经过 STAT/stdin；每次操作一个普通文件，最大 64 GiB，目录最多列举 1000 项并跳过符号链接、重解析点与特殊文件；隐藏项只由 UI 过滤，不改变访问权限。线上名称按平台无关规则校验（单个 UTF-8 组件、≤1024 字节、拒绝 `/`、`\`、NUL、控制字符、`.`/`..`），本机文件系统规则只在创建本机文件/目录时检查；因此 Windows 客户端能显示 POSIX 的 `a:b`，下载或新建时才返回本机路径错误（可恢复，连接继续）。接收方先规范化并固定目标目录句柄，子目录逐级不跟随链接地打开，相对该句柄独占创建临时文件，核对大小与哈希后以不覆盖方式提交；同名副本保留 ` (n)` 序号，并按目标文件系统组件上限在完整 UTF-8 字符边界截短基本名。新建文件夹同样相对固定父目录句柄创建（Windows 父句柄需 `FILE_ADD_SUBDIRECTORY`），不覆盖已有名称。若目标目录可被其他主体并发写入，同目录临时文件名仍存在竞态，不宣称完全消除 TOCTOU；源文件永不移动或删除。GUI 只消费有界结构化事件队列，对端网络操作与文件内容传输不占用 SDL 线程；本机主目录解析和目录枚举目前仍是 GUI 线程上的同步操作。多选由 GUI 侧队列串行执行（客户端一次只有一个待处理操作）；上传取消发送 ABORT 并复用连接，下载取消需要断开连接。文件页可在主窗口内显示，也可放入独立 SDL 窗口（自带 renderer 与按钮表）；`file_transfer_detach` 控制下次打开是否默认分离。Stop 会解除密码等待并 join。服务端当前仅监听 IPv4。

### 9 — 剪切板同步（17088，可选）

剪切板同步是活动发送端会话的伴随通道，**不单独建立会话，也不单独认证**：发送端在 17081 授权成功后（投屏/扩展），或在拼接控制器运行期间（17084，客户端先于 `kvmRunControllerResilient` 启动，随其自动重连），连接接收端的 17088。接收端只接受**当前 17081 或 17084 会话的对端源地址**（会话结束即关闭），并受 `clipboard_sync` 开关控制，因此不会弹出第二次密码或授权框。一条 TCP 连接双向同步 `ClipHello`/`ClipReply`（各 12 字节）之后的分帧消息：文本（UTF-8）、图片（Windows 为 `CF_DIB`，不含 14 字节 BMP 文件头；或 PNG）、以及**普通文件列表**。两端每约 350 ms 轮询本机剪切板（Windows 先查 `GetClipboardSequenceNumber`，未变化时不打开剪切板），比较 FNV 签名，仅发送变化，收到后写入本机并记录签名，避免回声。上限：文本 1 MiB、图片 32 MiB、文件最多 64 项 / 单文件 256 MiB / 合计 256 MiB；超过上限直接跳过而不截断。文件采用**立即复制**模型：发送端读取普通文件（跳过目录、同名只取第一个），接收端写入 `%LOCALAPPDATA%\Mivara\Clipboard\recv-…`（Linux 为 `$XDG_CACHE_HOME/mivara/clipboard/recv-…`），逐文件校验 SHA-256 后把本地路径放到剪切板（Windows `CF_HDROP`，Linux `text/uri-list`），因此可以直接粘贴。中止/断线会删除未完成的目录，已完成的目录最多保留 7 份。传输使用非阻塞事件循环 + 有界发送缓冲，双向大文件不会互相卡死。开关可热切换：发送端接收 stdin 的 `CLIP|enabled=0|1`，接收端在 `RX|reload` 时重读配置。Windows 使用原生剪切板；macOS 走 `pbpaste`/`pbcopy`（仅文本），Linux 走 `wl-paste`/`wl-copy`、`xclip` 或 `xsel`（文本、`image/bmp`、`image/png`、`text/uri-list`），均不存在时该功能不可用并打印一次 `[clip] no clipboard tool found` 告警（`.deb` 已声明 `xclip | wl-clipboard` 依赖，通用包需自行安装）。内容明文传输；文本不落盘，文件落在上述本机临时目录。

## 协议速查

| 项目 | 值 |
|------|-----|
| 握手魔数 | `0x54564853`（`'TVHS'`） |
| 协议版本 | `4` |
| 握手请求 `HsRequestV2` | 48 字节（12 × `uint32`） |
| 授权挑战 `HsAuthStart` | 64 字节（模式、KDF 参数、salt、nonce） |
| 身份扩展 `HsRequestExtV3` | 48 字节（发送端主机名） |
| 密码证明 `HsAuthProof` | 40 字节（HMAC-SHA256） |
| 握手响应 `HsResponseV2` | 36 字节 |
| 会话令牌 `HsResponseExtV3` | 60 字节（32 字节令牌 + 16 字节设备 ID，仅 OK） |
| 字节序 | 网络字节序（全部 `uint32`） |
| 帧数据包 | `[uint32 帧长][帧数据]` |
| 控制包 | `uint32 0xFFFFFFFF` + `uint32 ctrl_type` + 负载 |
| 分辨率变化 | 控制包 `CTRL_RESIZE`，负载为完整 `HsRequestV2` |
| 运行时调参 | 控制包 `CTRL_RECONFIG`，负载为完整 `HsRequestV2` |

| 字段 | 取值 |
|------|------|
| `mode` | `0`=镜像　`1`=扩展（拼接不走此协议，见 [17084 通道](#6--拼接通道软件-kvm17084)） |
| `codec` | `0`=原始　`1`=保留　`2`=H.264　`3`=H.265　`4`=AV1 |
| `codec_flags` | `bit0`=希望硬件编码 |
| `status` | `0`=OK　`1`=版本　`2`=编码　`3`=尺寸　`4`=解码器　`5`=旧协议　`6`=忙　`7`=密码/节流　`8`=授权超时　`9`=被拒绝　`10`=授权配置损坏 |
| `bitrate_kbps` | `0`=质量（CRF）模式 |
| `gop_frames` | `0`=默认 `2*fps` |

字段级布局见上文「[2 — 扩展握手](#2--扩展握手)」。

## 编解码

| 编码 | 说明 | 默认 |
|------|------|------|
| **H.264** | 画质/延迟均衡；硬件（NVENC/QSV/AMF/VAAPI）优先，回退 OpenH264（libopenh264） | ✅ |
| **H.265** | 同码率画质更好；硬件优先，回退 Kvazaar（libkvazaar，宽高需为 8 的倍数） | |
| **AV1** | 压缩率最高；硬件优先，回退 SVT-AV1 | |
| **原始** | 无损 RGB24，带宽最大；仅命令行 `--codec raw` 可用于本地诊断 | |

低延迟调优：无 B 帧、`zerolatency`、GOP=2×fps、resize 后立即 IDR。软件编码器使用切片线程（按 CPU 核心数取 2–4 个），避免帧线程带来的额外延迟。接收端默认使用多线程软件解码（帧 + 切片线程），单帧延迟约多一帧，但 1440p 直播流用单线程解码无法跟上；Windows 可用 `MIVARA_DECODE=hw` 启用 D3D11VA 硬件解码（实测 1440p 每帧回读约 11.7 ms，四线程软解约 5.3 ms，因此不作为默认）。4:4:4 始终走软件解码。硬件解码器打开后若连续 8 帧没有输出（某些驱动会静默失败），会自动重建为软件解码并等待下一个关键帧，不会因此黑屏或断开会话。桌面文字建议在设置中开启 4:4:4 色度（仅软件编码）。

带宽与延迟数据见 [性能](performance.md)。
