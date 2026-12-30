# Code signing policy / 代码签名声明

Mivara (幻屏) release binaries are **not code-signed** at present. No third-party signing service or certificate is used for the current releases. Mivara is open-source software licensed under AGPL-3.0-or-later; the source code is published at <https://github.com/wzy-777/Mivara>.

Mivara（幻屏）当前发布的二进制**未做代码签名**，当前版本不使用任何第三方签名服务或证书。Mivara 是以 AGPL-3.0-or-later 许可发布的开源软件，源代码公开于 <https://github.com/wzy-777/Mivara>。

## Scope / 范围

This policy covers all Windows release artifacts of **Mivara (幻屏)** published on the [GitHub Releases](https://github.com/wzy-777/Mivara-Releases/releases) page and the Gitee mirror — currently the installer `Mivara-Setup-<version>.exe` (and, where applicable, the executables and libraries it contains).

本声明适用于在 GitHub 发布仓库 `wzy-777/Mivara-Releases` 与 Gitee 镜像发布的所有 Windows 产物：安装包 `Mivara-Setup-<版本>.exe`（以及其中包含的可执行文件与库，如适用）。

## What this means / 这意味着什么

- Windows SmartScreen may show "Windows protected your PC" or "Publisher: Unknown" on first download or launch. / 首次下载或运行时 Windows SmartScreen 可能提示「Windows 已保护你的电脑」或「发布者：未知」。
- Verify the installer's SHA-256 against `SHA256SUMS.txt` from the same release before running it; the in-app updater also verifies the signed `latest.json` and will refuse an unverifiable update. / 运行前请用同一次发布的 `SHA256SUMS.txt` 核对安装包 SHA-256；应用内更新器还会验证签名清单 `latest.json`，校验不通过会拒绝安装。
- The virtual display driver package in `vdd/` is signed by its upstream author (Virtual Display Driver), not by Mivara. / `vdd/` 中的虚拟显示器驱动包由上游作者（Virtual Display Driver）签名，而非 Mivara 签名。
- If code signing is added in the future, this policy and the release notes will be updated before signed builds are distributed. / 如果未来启用代码签名，会在分发签名构建前更新本声明与发行说明。

Questions or corrections: please open an [issue](https://github.com/wzy-777/Mivara/issues).

如有疑问或更正，请提交 [issue](https://github.com/wzy-777/Mivara/issues)。
