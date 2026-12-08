# Mivara (幻屏)

中文 | [English](README_EN.md)

**零配置局域网投屏 · 无线扩展屏**

*献给双机双屏的你。*

把局域网里的任意一台电脑变成你的第二块屏幕。发送端采集画面并推流，接收端全屏显示；扩展模式下，系统里会多出一块真实的虚拟显示器，窗口和鼠标可以直接拖过去。

**官网：[mivara.link](https://mivara.link)** · [下载镜像](https://mivara.link/#download) · [对比与教程](https://mivara.link/guide/old-laptop-second-screen/)

[![Version](https://img.shields.io/badge/version-0.13.0-blue)](https://github.com/wzy-777/Mivara)
[![下载最新安装包](https://img.shields.io/badge/download-latest%20installer-brightgreen?logo=github&logoColor=white)](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-Setup.exe)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white)](#环境要求)
[![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20macOS-lightgrey)](#环境要求)
[![License: MIT / GPL-3.0](https://img.shields.io/badge/License-MIT%20%2F%20GPL--3.0-yellow.svg)](#许可证)

| 实际投屏（扩展 / 镜像） | 设备发现 |
|:---:|:---:|
| ![投屏中的主页会话卡与实时参数](docs/assets/streaming.png) | ![局域网设备自动发现](docs/assets/device-list.png) |

## 核心特性

- **扩展桌面** —— 真实虚拟显示器，窗口与鼠标可直接拖过去；退出自动清理，位置会被记住。
- **拼接（软件 KVM）** —— 一套键鼠控制两台电脑（Windows / Linux-X11），可随时切换方向，不传画面。
- **文件投放与传输** —— 拼接会话中把文件拖到屏幕边缘即可复制到对端（Windows / Linux-X11，仅复制）；另有双栏文件传输、队列与 SHA-256 校验。两者均默认开启。
- **剪切板同步** —— 投屏、扩展或拼接会话建立后，在 A 电脑复制的**文本、图片和普通文件**可直接粘贴到 B 电脑，反向亦可；只接受当前会话的对端，默认开启，可在「接收与安全」关闭（文件立即复制到对端临时目录，跳过目录并受大小限制）。
- **零配置发现** —— SSDP 自动发现局域网设备；多播被拦时可直连 IP。
- **低延迟高画质** —— H.264 / H.265 / AV1，硬件编码优先，最高 120 FPS，会话中可调编码与码率。
- **连接授权** —— 允许任意连接（新装默认）/ 仅允许密码 / 每次手动授权（推荐）；投屏、扩展、拼接与文件传输共用同一策略。
- **开箱即用** —— 开机自启动（Windows）与自动接收默认开启；Windows 下关闭仅收进托盘，会话继续；应用内检查更新。
- **跨平台** —— Windows 10/11、Linux（X11）、macOS 10.15+；扩展模式需要 Windows 发送端。

## 和 Spacedesk / Deskreen 的区别

- **vs Spacedesk**：Spacedesk 的接收端覆盖 Windows、Android、iOS 与浏览器，适合手机、平板或临时设备；Mivara 两端都是原生客户端，面向「另一台电脑」，扩展桌面、拼接键鼠与文件传输是为双机工作流设计的。[详细对比](https://mivara.link/vs/spacedesk/)
- **vs Deskreen**：Deskreen 用浏览器接收，接收端零安装；Mivara 两端都装客户端，换来更低延迟、可操作的扩展桌面和键鼠共享。[详细对比](https://mivara.link/vs/deskreen/)
- **只想把旧笔记本当第二块屏**：[完整教程](https://mivara.link/guide/old-laptop-second-screen/)

## 快速开始

### Windows（推荐）

1. 下载 [Mivara-Setup.exe](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-Setup.exe)（也可以到 [Releases](https://github.com/wzy-777/Mivara/releases) 选择版本）。GitHub 访问慢时可用官网镜像：[mivara.link/#download](https://mivara.link/#download)。
2. 双击安装。安装包未做代码签名，可能出现 SmartScreen 提示，见[下文](#windows-smartscreen-提示说明)。
3. 接收端打开 Mivara。新装默认已开启接收且授权方式为「允许任意连接」，同一局域网内的发送端可直接连接，不会再弹授权窗；若网络不完全可信，先到「设置 → 接收与安全」改为「仅允许密码连接」或「每次手动授权」。发送端点「连接设备」，选择设备后点「投屏」「扩展」或「拼接」（拼接两端均支持 Windows 或 Linux/X11，详见[使用指南](docs/zh/usage.md#拼接软件-kvm)）。

> 扩展模式需要安装一次虚拟显示器驱动，详见[虚拟显示器驱动](docs/zh/virtual-display.md)。

### Linux

1. 下载 [Mivara-linux-x86_64.tar.gz](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-linux-x86_64.tar.gz)（通用包）或 [Mivara-linux-amd64.deb](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-linux-amd64.deb)（Ubuntu 22.04）；ARM64 设备下载 [Mivara-linux-aarch64.tar.gz](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-linux-aarch64.tar.gz)（通用包）或 [Mivara-linux-arm64.deb](https://github.com/wzy-777/Mivara/releases/latest/download/Mivara-linux-arm64.deb)（Ubuntu 22.04）。
2. 安装（deb 或通用包）：
   - Ubuntu：`sudo apt install ./Mivara-linux-amd64.deb`
   - Ubuntu（ARM64）：`sudo apt install ./Mivara-linux-arm64.deb`
   - 其他发行版：解压对应架构的压缩包后进入目录运行 `./install.sh`（默认安装到 `~/.local`；`sudo ./install.sh` 安装到 `/usr/local`）
3. 从应用菜单启动「Mivara」，或在终端运行 `mivara`。Linux 端支持投屏、接收、文件传输，以及作为拼接的控制端或被控端（X11 会话）；扩展模式需要 Windows 发送端。

> 通用包已内置 FFmpeg/SDL/libcurl 等运行时库，只需系统提供 glibc 2.35+ 与 X11 桌面；`.deb` 按 Ubuntu 22.04 的 FFmpeg ABI 构建。剪切板同步在 Linux 上还需要 `xclip`（X11）或 `wl-clipboard`（Wayland）：`.deb` 会自动安装 xclip，通用包请自行安装。详见[构建与打包](docs/zh/building.md#linux-预编译包)。

### 从源码运行

```bash
git clone https://github.com/wzy-777/Mivara.git
cd Mivara
make install-deps    # 安装系统依赖
make                 # 构建 bin/app、bin/sender、bin/receiver
./bin/app            # 启动图形界面
```

其他平台与打包步骤见[构建与打包](docs/zh/building.md)。

## 环境要求

| 平台 | 版本 | 依赖 |
|------|------|------|
| Windows | Windows 10 1903+ / Windows 11 | 安装包已含运行时 DLL；从源码构建需 MinGW-w64（MSYS2），不支持 MSVC |
| Linux | Ubuntu 18.04+ / Debian 10+ / Fedora 32+ / Arch | X11、GCC 8+、libX11、SDL2、SDL2_ttf、任一系统中文字体 |
| macOS | Catalina 10.15+ | Clang 12+、SDL2、SDL2_ttf（`brew install sdl2 sdl2_ttf`） |

- `sender` / `app` 内嵌 `requireAdministrator` 清单，启动时需确认一次 UAC；`receiver` 不需要管理员权限。
- 扩展模式依赖 Windows 间接显示驱动，只需安装一次，见[虚拟显示器驱动](docs/zh/virtual-display.md)。
- Linux 预编译包：通用 `.tar.gz` 需要 glibc 2.35+（X11 桌面）；`.deb` 面向 Ubuntu 22.04。更旧的发行版请从源码构建。

## 文档

| 文档 | 内容 |
|------|------|
| [官网](https://mivara.link) | 产品介绍、下载镜像、对比与教程 |
| [使用指南](docs/zh/usage.md) | 显示模式、界面流程、快捷键、设置与连接历史 |
| [架构与协议](docs/zh/architecture.md) | 目录结构、工作流程、协议 v3 与连接授权、编解码与附加服务 |
| [构建与打包](docs/zh/building.md) | 环境要求、依赖安装、编译、Windows 与 Linux 安装包 |
| [虚拟显示器驱动](docs/zh/virtual-display.md) | MttVDD 驱动安装与分辨率配置 |
| [网络与防火墙](docs/zh/network.md) | 端口、防火墙规则、网络要求 |
| [性能](docs/zh/performance.md) | 带宽、延迟与统计输出 |
| [故障排除](docs/zh/troubleshooting.md) | 常见问题、SmartScreen 提示、诊断命令 |
| [路线图](docs/zh/roadmap.md) | 已完成与计划中的功能 |

English documentation: [docs/en](docs/en/) · [README_EN.md](README_EN.md)

## Windows SmartScreen 提示说明

安装包目前未做代码签名，首次下载或运行时可能出现「通常不会下载」「Windows 已保护你的电脑」或「发布者：未知」——这是 SmartScreen 的信誉提示，不是报毒。建议先校验 SHA-256（见对应 Release 说明与 `SHA256SUMS.txt`）：

```powershell
Get-FileHash "$HOME\Downloads\Mivara-Setup.exe" -Algorithm SHA256
```

校验一致后：浏览器下载栏「…」→「保留」；双击安装包 →「更多信息」→「仍要运行」。完整说明见[故障排除 · SmartScreen](docs/zh/troubleshooting.md#windows-smartscreen-提示说明)。

## 安全

Mivara 面向**可信局域网**设计。接收端支持每次手动授权、密码连接或允许任意连接；**新装（以及 config.ini 缺少相应键的升级）默认「允许任意连接」并自动开启接收**。8081（视频与授权）、8084（拼接键鼠）与 8086（双向文件传输，默认开启）执行同一策略，8085（拼接文件投放，默认开启）与 8087（反向投放监听，随其开启）由当前拼接会话的一次性令牌把关，8088（剪切板同步，默认开启）只接受当前已授权会话的对端地址，8082（计算卸载）与 8083（端口检查）只接受本次已授权会话的令牌。请仍然注意：

- **授权≠加密**。密码只用于准入校验（本机保存 PBKDF2 记录，验证用 HMAC 应答，密码不出网），**画面、拼接事件、剪切板内容与文件内容本身不加密**，链路上的其他设备仍可截获内容。
- 默认的「允许任意连接」会让任何能访问该端口的设备直接接入，并把本次会话令牌交给它，因此 8082（计算卸载）与 8083（端口检查，可结束进程）也对其开放；默认配置还同时开启了文件传输、文件投放与剪切板同步。只在完全可控的网络里使用，否则请改为「仅允许密码连接」或「每次手动授权」。
- 不要把这些端口映射到公网。漏洞报告方式与完整威胁模型见 [SECURITY.md](SECURITY.md)。

## 致谢

虚拟显示器驱动来自 **[VirtualDrivers/Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)**。

第三方组件及其许可证见 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。

## 许可证

**源码**以 [MIT](LICENSE) 发布 © 2026 wzy-777。发布版的 `sender` / `receiver` 链接了 GPL 系列 FFmpeg（Windows 为 GPL-3.0-or-later；Linux 发行版为 GPL-2.0-or-later），因此这两个二进制统一按 **GPL-3.0-or-later** 分发（全文见 [LICENSES/GPL-3.0-or-later](LICENSES/GPL-3.0-or-later)）；`app` 不链接 FFmpeg。第三方组件清单与 FFmpeg 对应源码的获取方式见 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。

---

<div align="center">

**Linux • Windows 10/11 • macOS —— 一套代码，全平台运行。**

</div>
