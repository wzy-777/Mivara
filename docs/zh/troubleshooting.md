# 故障排除

> [文档索引](../README.md) · [返回 README](../../README.md) · [English](../en/troubleshooting.md)

本页按现象列出常见问题与解决办法。与虚拟显示器驱动相关的报错见[虚拟显示器驱动](virtual-display.md)，与构建、运行时 DLL 闭包相关的问题见[编译](building.md)。

## 常见问题

| 现象 | 原因 | 解决 |
|------|------|------|
| No receivers found | UDP 11900 多播/广播均被拦 | 用直连模式 `sender <IP>` |
| 程序秒退 / 接收端无日志 | `receiver`/`app` 是 GUI 子系统（-mwindows），stdout 丢弃 | sender 自带控制台日志；receiver/app 需手动用 `-mconsole` 重新链接看输出（见[编译](building.md)） |
| 找不到 *.dll | 运行时 DLL 闭包不全 | 运行 `make copy-dlls` 补齐闭包（用 `objdump -p` 递归解析导入表；不要用 `ldd`，它对 `requireAdministrator` 的 sender/app 静默无输出；sdl2-compat 所需的 `SDL3.dll` 会自动补入）；DLL 需与 exe 同目录（`bin/`）；详见[编译](building.md) |
| Connection refused | 接收端未运行 | 检查 17081 端口，重启接收端 |
| 点击设备提示「连接失败」或日志出现 TCP probe failed | 程序先做 TCP 预检：被拒说明对端接收服务未监听 17081/17084；超时说明 SYN 丢失或延迟过高（常见于对端 Wi-Fi 省电、信号差） | 预检会自动重试约 7.5 秒，期间界面显示「正在连接」且可点「停止」；被拒时检查对端是否开启接收。超时则检查双方 Wi-Fi；Linux 对端 `app.log` 会提示开启省电的无线网卡，可执行 `sudo iw dev <接口> set power_save off`，持久化用 `nmcli con modify <连接名> 802-11-wireless.powersave 2` |
| "Virtual display driver is not installed on the sender" | 发送端未安装 MttVDD（旧安装器只复制了文件） | 重新安装并保留虚拟显示驱动任务，或按[手动安装与修复](virtual-display.md)运行脚本 |
| "MttVDD is installed, but no virtual monitor was exposed" | 驱动存在但无法启用或没有暴露显示器 | 检查设备管理器中的 Root\MttVDD 状态和 `vdd\install_log.txt`；详见[虚拟显示器驱动](virtual-display.md) |
| 扩展模式黑屏 / 无画面 | 两端握手不一致（模式值 0=镜像 1=扩展） | 接收端与发送端使用同版本二进制 |
| 断开后虚拟屏仍在「设置 → 屏幕」 | 旧版本只做 CCD 分离，或未以管理员运行 | 已修复：退出时禁用 Root\MttVDD 设备（需管理员权限运行 sender/app）。若日志出现 disable 失败，可在设备管理器手动禁用「Virtual Display Driver」。驱动说明见[虚拟显示器驱动](virtual-display.md) |
| 「检查更新」失败（DNS 解析失败 / 请求超时 / 安全连接失败 / 无法连接代理服务器等） | 检查访问 GitHub 发布仓库、Gitee 镜像、mivara.link 官网镜像；直连不稳定时（企业网络或大陆网络常见）会失败。Linux/macOS 的更新走 libcurl，可读环境变量或 `config.ini` 的 `update_proxy`；若上次检查成功发现过新版本，界面会显示「无法刷新」并保留该版本可下载；原始 curl 诊断写入 `app.log` | 在 `~/.config/mivara/config.ini` 写入 `update_proxy=http://127.0.0.1:7890`（`direct` 表示强制直连，空表示跟随 `https_proxy` 等环境变量）后重启应用；Windows 使用系统代理。也可点「打开下载页」用浏览器（走系统代理/VPN）手动下载；安装新版本前建议先在应用内「退出」，确保虚拟显示器正确卸载 |
| 「更新签名校验失败 / 未找到更新清单 / 更新清单版本回退」 | 更新清单 `latest.json` 未通过 Ed25519 验签、格式异常，或版本低于本机已见过的最高版本。可能原因：发布未同步到某个源、密钥轮换未完成，或网络中间人篡改。客户端按 fail-closed 处理，**不会自动安装** | 点「打开下载页」用浏览器手动下载，并核对 GitHub Release 与官网的版本/哈希；刚发布的版本等两源同步后再点「重试」。不要关闭系统时间或修改 `last_seen_update_version` 来绕过回退保护，除非确认是误报 |
| 点「下载更新」提示「未找到校验文件」 | 该 Release 未附带 `SHA256SUMS.txt` / `SHA256SUMS-linux.txt`（应用内安装要求有哈希锚点，缺失时不做应用内安装） | 用「打开下载页」手动下载安装即可 |
| 点「下载更新」提示「当前架构暂无安装包」 | 该 Release 没有当前架构（如 aarch64）的固定名包 | 用「打开下载页」选择对应架构；或等待该架构的发布产物 |
| Linux 点「立即安装」后应用退出但没有重启 | 提权安装被取消（pkexec 密码框）、apt 锁被占用或发行版依赖不满足 | 查看 `~/.cache/mivara/updates/install.log`，按日志手动执行 `sudo apt install ~/.cache/mivara/updates/Mivara-linux-*.deb`，便携包则解压后运行 `./install.sh` |
| 下载/运行时 SmartScreen 提示（「通常不会下载」「未知发布者」） | 安装包未做代码签名 + 新文件无下载信誉（正常信誉提示，非报毒） | 校验 SHA-256 后按提示继续，详见 [Windows SmartScreen 提示说明](#windows-smartscreen-提示说明) |
| 拼接时偶尔自动断开 / 主页拼接卡片显示「连接中断，正在自动重连…」 | 本机网卡切换（USB 网卡休眠、Wi-Fi 自动接管）或对端重启使 TCP 17084 连接失效；不是心跳误判 | 控制器会自动重连（1/2/4/8/16/30 秒退避），期间可点「停止」；查看日志 `[kvm] connection lost: <reason>` 与 `STAT|event=stitch|state=reconnecting|reason=…` 定位原因。若是 USB 有线网卡，可在设备管理器/网卡高级设置关闭「Selective suspend」或延长空闲超时，并关闭不需要的 Wi-Fi 自动连接；接收端为手动/密码策略时重连需要再次授权；对端 IP 已变化时自动重连会一直失败，需先点「停止拼接」结束重连，再重新搜索设备 |
| 拼接时拖拽文件没有复制 | 两端未开启文件投放；发送开关在拼接建立后才打开且旧会话未重连；17085 被防火墙拦截；`bin/stitchcap.exe` 缺失或被安全软件拦截；落点不是资源管理器/桌面 | 在「设置 → 文件与剪切板」分别开启接收端「允许对端发送文件」和发送端「拖拽到边缘发送文件」并保存；会话中修改发送开关会自动按新配置重连拼接（对端需重新确认），接收端开关保存即生效；放行 TCP 17085（反向拖回还需放行控制端的 TCP 17087）；确认 `bin/stitchcap.exe` 与 exe 同目录；拖到资源管理器窗口或桌面，无法识别时会回退到 `Downloads\Mivara`（或 `%LOCALAPPDATA%\Mivara\Received`）。仍失败时看日志 `STAT|event=drop` 的 `ready/capture/release/sending/receiving/done/error` 各阶段定位断点；需要捕获层细节时，在发送端进程环境设置 `MIVARA_DROP_TRACE=1` 和 `MIVARA_STITCHCAP_TRACE=1` 后重连拼接，读取 `%TEMP%\mivara-dropctl-trace.log` 与 `%TEMP%\mivara-stitchcap-trace.log` |
| 拖进对端马上弹回本机、拖拽复制被取消 | 进入对端后稍微回摆鼠标就触发了"返回本机"，拖拽被中止 | 已改为：文件拖拽期间需要明确向外多推约 24 像素才交还控制。进入对端后继续向目标位置移动、松手完成复制即可；反向（被控端拖回控制端）落在控制端桌面，松手后自动交还 |
| 点击「文件」后提示未启用 / 无法连接 | 对端未打开「允许文件传输」、接收未启动、17086 被拦截，或两端版本不一致 | 对端在「设置 → 文件与剪切板」开启「允许文件传输」并启动接收；两端升级后重试；按需放行 TCP 17086；密码或手动授权仍需正常完成 |
| 文件传输上传/下载提示「路径无效」或「名称或大小超出限制」 | 对端文件名包含本机不接受的字符（Windows 的 `: * ? " < > \|`、保留名、结尾点/空格），或超过本机组件长度上限 | 在对端重命名后重试；同名冲突会自动截短并加序号，但原名称本身非法或超长时无法在本机创建 |

## Windows SmartScreen 提示说明

从 GitHub 直接下载的安装包，在部分 Windows 10/11 上会遇到以下提示——都是 **SmartScreen 的信誉提示（文件未签名 + 新发布、下载量少），不是报毒**：

| 提示 | 出现位置 | 原因 |
|------|----------|------|
| 「Mivara-Setup.exe 通常不会下载。打开前请确保信任…」 | 浏览器下载栏 | 该文件尚无下载信誉（Microsoft Defender SmartScreen 常规检查） |
| 「Windows 已保护你的电脑」 | 双击运行时（可能） | 安装包未做代码签名 |
| 「发布者：未知」 | UAC 提权窗口 | 同上（未签名） |

先校验文件完整性（结果应与对应 Release 说明中的 SHA-256 一致）：

```powershell
Get-FileHash "$HOME\Downloads\Mivara-Setup.exe" -Algorithm SHA256
```

校验一致后按正常流程继续：

1. 浏览器下载条目旁「…」→「保留」；
2. 双击安装包 →「更多信息」→「仍要运行」。

> 若仍有顾虑：`属性 → 常规 → 解除锁定`（或 PowerShell `Unblock-File`）是 Windows 官方的「我已确认信任此文件」操作，可先校验哈希再执行。

（本安装包目前未做代码签名，这是未签名软件的常见现状。）

## 诊断命令

```bash
netstat -tulpn | grep -E '17081|17083|11900'        # 接收端核心端口
nc -zv <接收端IP> 17081                            # TCP 可达性
make check                                        # 环境自检
```
