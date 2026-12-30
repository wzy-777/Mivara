# 虚拟显示器驱动

> [文档索引](../README.md) · [返回 README](../../README.md) · [English](../en/virtual-display.md)

扩展模式依赖 Windows 间接显示驱动（IddCx）提供一块真实的虚拟显示器。本页说明驱动来源、一次性安装步骤与分辨率配置；设备在每次会话中的启用、附加与清理流程，见[架构与协议](architecture.md)。

## 驱动来源

本项目适配 **[VirtualDrivers/Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)**（MIT 协议，SignPath 正规签名）。

随安装包提供的驱动按系统版本选择：

- **Windows 11**：上游 **26.12.3**（2026-12-03），包含重启虚拟显示设备时 Direct3D 清理卡顿的修复，以及 IddCx 1.11 能力（D3D12 交换链、DisplayID、Virtual I2C、静态桌面重编码）。这些 1.11 功能仅在 Windows 11 26H1 及以上且显卡支持时启用，其他系统自动回退到 D3D11/旧路径。D3D12 默认开启；如需强制 D3D11，可在 `vdd_settings.xml` 写入 `<D3D12SwapChain>false</D3D12SwapChain>`。
- **Windows 10**：上游 **25.7.23** 驱动包（其 x64 二进制与 24.12.24 相同）。26.12.3 在上游存在 Windows 10 安装后不出现虚拟显示器的未解决问题，因此 Windows 10 继续使用经验证的旧版驱动，不随本次升级变化。
- **ARM64**：Windows 11 ARM64 上上游 ARM64 驱动包目前仍可能需要测试签名或 Microsoft 签名才能通过代码完整性校验（上游已知问题）；无法正常安装时请使用 x64 发送端。

## 安装与生命周期

驱动**只需在发送端安装一次**，接收端不需要它。装好后无需任何手动操作——sender 会在扩展会话开始时自动启用设备并激活虚拟显示器、结束时分离并禁用设备（彻底从「设置 → 屏幕」消失）。每次会话的具体启用/禁用、CCD 附加/分离与退出路径，见[架构与协议](architecture.md)。

### 安装方式

Windows 安装器会在开始时检测 `Root\MttVDD` 设备：未安装时显示并默认勾选「安装虚拟显示驱动（扩展模式需要，推荐）」，复制文件后自动完成驱动入库、创建设备并选择与系统版本、架构匹配的驱动包；**已安装时显示默认不勾选的「强制重新安装虚拟显示驱动」**。交互式升级以及应用内「立即安装」的静默升级时，安装器仍会调用安装脚本比较已安装驱动版本与随包驱动版本：随包版本更新时自动执行驱动更新（不会降级），已是最新或版本无法识别时保持原驱动不动、只补齐配置目录与缺失的兼容配置项。其他静默安装（`/VERYSILENT`，如 winget 升级）不会自动更新驱动，以免无人值守时卡在驱动确认框。无需扩展模式时可以取消勾选；镜像投屏和接收功能不依赖此驱动。

安装脚本会确保驱动与 Mivara 读取同一份 `vdd_settings.xml`：若注册表 `VDDPATH` 未设置或无效，会将其设为 `%SystemRoot%\System32\drivers\UMDF`；已有合法设置时保持不变。已有配置不会被覆盖；旧版 x86 配置缺少的光标上限与颜色格式项会被补齐。更新前如果设备处于启用状态会先禁用，更新后校验设备报告的驱动版本；脚本可重复执行，任何关键步骤失败都会返回非零状态，安装器会显示错误及日志位置。

### 手动安装与修复

旧版本安装器只复制驱动文件。升级后如果仍无法扩展，请在发送端的管理员 PowerShell 中运行（`-Reinstall` 用于强制重装已存在的驱动；不带参数时会按版本只更新旧驱动）：

```powershell
cd "C:\Program Files\Mivara\vdd"   # 安装到其他位置时自行调整
powershell -NoProfile -ExecutionPolicy Bypass -File .\install_vdd.ps1 -Reinstall
```

脚本会保留已有分辨率配置并核对 `Root\MttVDD` 设备。失败时查看同一目录的 `install_log.txt`；发送端日志还会区分「未安装驱动」「设备无法启用」和「设备已安装但未暴露虚拟显示器」。

### 分辨率说明

扩展模式会**先询问接收端当前的分辨率**（一次零窗口探测），再把虚拟显示器配置成相同尺寸，因此扩展屏可以 1:1 显示、不会因为两边比例不同而拉伸。虚拟显示器默认置于现有桌面右侧；在 Windows「显示设置」里把它拖到其他方向（左/右/上/下，含间距和偏移）后，Mivara 会在会话结束时按接收端设备 ID 分别记住这个位置，下次扩展自动恢复。每台被控端的位置保存在 `%LOCALAPPDATA%\Mivara\extend_pos.ini`（无设备 ID 的旧对端按 IP:端口记录；`extend.pos` 保留最近一次位置，作为尚未记录过的新设备的默认值）；删除对应文件即可恢复默认的右侧摆放。

驱动只在启动时读取一次 `vdd_settings.xml` 中的模式列表，列表里没有的尺寸无法应用。因此：

- 列表里已有接收端尺寸时直接使用（内置 800x600、1366x768、1920x1080、2560x1440、3840x2160，每个尺寸提供 60 Hz 与 30 Hz 回退）。
- 列表里没有时，sender 会**自动**把该尺寸追加进 `vdd_settings.xml`（首次写入前备份为 `vdd_settings.xml.mivara.bak`，写入后回读校验），并重启一次虚拟显示设备让驱动重新加载。不再弹出授权询问；如不希望修改系统文件，可在 `config.ini` 设置 `vdd_mode_write=never`（默认 `always`，旧配置的 `ask` 按 `always` 处理）。若此时虚拟屏正被占用（例如上次异常退出遗留的会话），本次不会改动文件，新模式会在下一次会话开始时加载。
- Mivara 追加的尺寸带标记；当模式数量接近 IddCx 上限（驱动每份列表 100 个）时，会自动淘汰最早追加的尺寸，不会修改手动写入的条目。
- 如果既没有精确模式、也没有获得写入授权，sender 会选择驱动中**最接近的比例**，接收端再把画面按比例居中显示——多出来的部分是黑边，而不是拉伸。
- 自动匹配会把虚拟显示器设成接收端的完整分辨率：接收端是 4K 时，采集、编码和带宽也会随之增加。若想省资源，可在 `config.ini` 用 `extend_res` 指定较小的尺寸，接收端会黑边居中，仍然不会拉伸。

手动指定尺寸可用命令行 `--extend-res 2560x1600`，或在 `config.ini` 中设置 `extend_res=2560x1600`（默认 `auto`）。写入的模式会在扩展会话期间出现在发送端 Windows「设置 → 屏幕 → 显示器分辨率」列表中，可直接选择；之后每次扩展会话都仍然可用。

> `vdd_settings.xml` 的目录优先取注册表 `HKLM\SOFTWARE\MikeTheTech\VirtualDisplayDriver` 的 `VDDPATH`（目录形式，驱动只读取这一项），否则驱动使用默认目录 `C:\VirtualDisplayDriver`。Mivara 安装脚本会在 `VDDPATH` 缺失或无效时将其设为 `C:\Windows\System32\drivers\UMDF`（XML 也安装在此处）；手动安装且没有注册表项时，Mivara 会优先使用已存在的 `C:\VirtualDisplayDriver\vdd_settings.xml`，否则才回退到 UMDF 目录。写入需要管理员权限（sender 自带 `requireAdministrator` 清单）。同一注册表键下的 DWORD 开关（如 `HARDWARECURSOR`、`D3D12SWAPCHAIN`）优先级高于 XML。
