# Mivara-Releases

**Mivara（幻屏）官方公开发布仓库** · Official public release repository for Mivara

Mivara 是免费开源的**跨平台局域网投屏工具**，以 [AGPL-3.0-or-later](LICENSE) 许可发布，源代码见 [wzy-777/Mivara](https://github.com/wzy-777/Mivara)。本仓库存放可直接下载的发布产物：Windows 安装包、Linux 安装包、校验和、带 Ed25519 签名的更新清单（`latest.json` / `latest.json.minisig`），以及 Gitee 附件定位表，并附带用户文档与许可证文本。许可证见 [LICENSE](https://github.com/wzy-777/Mivara-Releases/blob/main/LICENSE)。

Mivara is free, open-source **cross-platform LAN screen-mirroring software** licensed under [AGPL-3.0-or-later](LICENSE); the source code is at [wzy-777/Mivara](https://github.com/wzy-777/Mivara). This repository hosts the release artifacts (Windows installer, Linux packages, checksums, the Ed25519-signed update manifest and the Gitee attachment locator map) together with user documentation and license texts. See [LICENSE](https://github.com/wzy-777/Mivara-Releases/blob/main/LICENSE).

## 下载 · Downloads

- 官网与说明：[mivara.link](https://mivara.link/)
- GitHub 最新版本：[Releases](https://github.com/wzy-777/Mivara-Releases/releases/latest)
- Gitee 国内镜像：[Zhiyuan_WZY/Mivara-Releases](https://gitee.com/Zhiyuan_WZY/Mivara-Releases/releases)
- Windows 固定名安装包：`Mivara-Setup.exe`
- Linux：`Mivara-linux-x86_64.tar.gz` / `Mivara-linux-aarch64.tar.gz`（通用包）与
  `Mivara-linux-amd64.deb` / `Mivara-linux-arm64.deb`（Ubuntu 22.04）

## 文档 · Documentation

- [安装与系统要求](https://github.com/wzy-777/Mivara-Releases/blob/main/docs/zh/building.md) · [Installation & Requirements](https://github.com/wzy-777/Mivara-Releases/blob/main/docs/en/building.md)
- [使用指南](https://github.com/wzy-777/Mivara-Releases/blob/main/docs/zh/usage.md) · [User Guide](https://github.com/wzy-777/Mivara-Releases/blob/main/docs/en/usage.md)
- [文档索引](https://github.com/wzy-777/Mivara-Releases/blob/main/docs/README.md)
- [安全策略 / Security Policy](https://github.com/wzy-777/Mivara-Releases/blob/main/SECURITY.md)

## 校验 · Verification

- Windows 校验和见每次发布的 `SHA256SUMS.txt`，Linux 见 `SHA256SUMS-linux.txt`。
- 应用内更新使用签名的 `latest.json` + `latest.json.minisig`；客户端内置公钥验签，并只接受清单声明的 SHA-256 与文件大小。
- Gitee 发行版附件与 GitHub 发布仓库是同一批构建产物；`gitee-assets-<tag>.txt` 只是附件地址定位表，不参与签名，下载后的字节仍按签名清单校验。

## 第三方组件 · Third-party notices

第三方组件与许可证清单随安装包分发，也保存在本仓库的
[THIRD-PARTY-NOTICES.md](https://github.com/wzy-777/Mivara-Releases/blob/main/THIRD-PARTY-NOTICES.md) 与
[LICENSES/](https://github.com/wzy-777/Mivara-Releases/tree/main/LICENSES)。发布包内的 `sender` / `receiver` 动态链接 **LGPL-3.0-or-later** 的 FFmpeg 共享库（固定版本 LGPL 构建，不含 x264/x265 等 GPL 组件）。
