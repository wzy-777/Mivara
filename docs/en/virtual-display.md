# Virtual Display Driver

> [Docs index](../README.md) · [Back to README](../../README_EN.md) · [中文](../zh/virtual-display.md)

Extend mode relies on a Windows indirect display driver (IddCx) to provide a real virtual monitor. This page covers the driver's provenance, the one-time installation steps and resolution configuration; for how the device is enabled, attached and cleaned up during each session, see [Architecture & Protocol](architecture.md).

## Driver Provenance

This project adapts **[VirtualDrivers/Virtual-Display-Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver)** (MIT license, properly signed via SignPath).

The installer ships the driver version matched to the OS:

- **Windows 11**: upstream **26.12.3** (2026-12-03), which includes the Direct3D cleanup stall fix when restarting the virtual display adapter and the IddCx 1.11 capabilities (D3D12 swap chain, DisplayID, Virtual I2C, static desktop reencode). Those 1.11 features activate only on Windows 11 26H1+ with a supported GPU; other systems fall back to D3D11/legacy paths. D3D12 is on by default; to force D3D11, set `<D3D12SwapChain>false</D3D12SwapChain>` in `vdd_settings.xml`.
- **Windows 10**: upstream **25.7.23** driver package (its x64 binaries are identical to 24.12.24). Upstream has open reports that 26.12.3 installs without exposing a virtual monitor on Windows 10, so Windows 10 stays on the verified legacy driver and does not change with this upgrade.
- **ARM64**: on Windows 11 ARM64 the upstream ARM64 package may still require test signing or a Microsoft signature to pass code-integrity enforcement (a known upstream issue); use an x64 sender if it cannot be installed.

## Installation and Lifecycle

The driver **only needs to be installed once on the sender**; the receiver does not need it. Afterwards no manual steps are needed — sender enables the device and attaches the virtual display when an extend session starts, and detaches + disables it when the session ends (so it disappears from Settings > Display completely). For the per-session enable/disable, CCD attach/detach and exit paths, see [Architecture & Protocol](architecture.md).

### Installation

The Windows installer checks for the `Root\MttVDD` device when it starts: if the driver is missing it shows "Install virtual display driver (required for Extend, recommended)" checked by default, then stages the driver, creates the device and selects the package matching the OS version and architecture; **if the driver is already installed it shows an unchecked "Force reinstall virtual display driver" task instead**. During an interactive upgrade and the app's silent "Install now" update the installer still runs the install script to compare the installed driver version with the bundled one: a newer bundled version is updated automatically (never downgraded), while an up-to-date or unrecognised version leaves the driver alone and only fills in the settings directory and missing compatibility keys. Other silent installs (`/VERYSILENT`, such as winget upgrades) do not auto-update the driver, so unattended setups never block on the driver confirmation dialog. You can opt out if Extend is not needed; mirroring and receiving do not depend on this driver.

The script makes sure the driver and Mivara read the same `vdd_settings.xml`: if registry `VDDPATH` is missing or invalid it is set to `%SystemRoot%\System32\drivers\UMDF`; an existing valid value is kept. Existing settings are never overwritten; cursor-cap and colour-format keys missing from older x86 files are added. An enabled device is disabled before updating, and the device's reported driver version is verified afterwards. The script is safe to rerun, and every critical step is checked: a failure returns a non-zero status and the installer shows the error and log path instead of treating it as success.

### Manual Installation and Repair

Older installers only copied the driver files. If Extend still fails after upgrading, run this on the sender in an administrator PowerShell (`-Reinstall` forces a reinstall of an existing driver; without it the script only updates an older driver):

```powershell
cd "C:\Program Files\Mivara\vdd"   # adjust if installed elsewhere
powershell -NoProfile -ExecutionPolicy Bypass -File .\install_vdd.ps1 -Reinstall
```

The script preserves existing resolution settings and verifies the `Root\MttVDD` device. If it fails, review `install_log.txt` in the same directory. Sender logs also distinguish a missing driver, a device that cannot be enabled, and an installed device that exposes no virtual monitor.

### Resolution Notes

Extend mode **asks the receiver for its current resolution first** (a zero-window probe) and then configures the virtual display to the same size, so the extended screen is 1:1 instead of stretched when the two aspect ratios differ. The virtual display starts right of the existing desktop by default; after you move it in Windows Display settings (left / right / top / bottom, including gaps and offsets), Mivara remembers that placement per receiver device id when the session ends and restores it on the next extend session. Each receiver's placement lives in `%LOCALAPPDATA%\Mivara\extend_pos.ini` (peers without a device id fall back to IP:port; `extend.pos` keeps the latest placement as the default for a receiver with no record yet); delete the relevant file to return to the default right-of-desktop position.

The driver reads its mode list from `vdd_settings.xml` once at start-up; a size that is not in the list cannot be applied. Therefore:

- If the list already contains the receiver's size, it is used directly (the shipped list has 800x600, 1366x768, 1920x1080, 2560x1440 and 3840x2160, each at 60 Hz with a 30 Hz fallback).
- If it does not, the sender appends the size to `vdd_settings.xml` **automatically** (the original is backed up once as `vdd_settings.xml.mivara.bak` and the result is re-read and verified), then restarts the virtual display device once so the driver reloads it. There is no consent prompt any more; set `vdd_mode_write=never` in `config.ini` to keep the system file untouched (default `always`; an old `ask` value is treated as `always`). If the virtual display is currently in use (e.g. a leftover session after a crash), the file is left untouched this time; the new mode loads at the next session.
- Mivara marks the sizes it adds; when the mode count approaches the IddCx limit (100 per driver list), it drops the oldest Mivara-added size and never touches manually written entries.
- Without an exact mode and without write permission, the sender picks the **closest aspect ratio** the driver exposes and the receiver centres the picture with black bars instead of stretching it.
- Matching uses the receiver's full resolution: a 4K receiver also raises capture, encoding and bandwidth. To save resources, set a smaller `extend_res` in `config.ini`; the receiver then centres the picture with black bars, still without stretching.

To force a size manually, use `--extend-res 2560x1600` on the command line or set `extend_res=2560x1600` in `config.ini` (default `auto`). Added modes appear in the sender's Windows Settings > Display > Display resolution list while the extend session is running and can be selected there; they remain available to every later extend session.

> The settings directory comes from registry `HKLM\SOFTWARE\MikeTheTech\VirtualDisplayDriver` value `VDDPATH` (a directory; the only override the driver reads), otherwise the driver uses its default `C:\VirtualDisplayDriver`. When `VDDPATH` is missing or invalid, Mivara's install script sets it to `C:\Windows\System32\drivers\UMDF` (where it also installs the XML); with a manual install and no registry value, Mivara prefers an existing `C:\VirtualDisplayDriver\vdd_settings.xml` and falls back to the UMDF directory only if that is absent. Writing requires administrator rights (the sender carries a `requireAdministrator` manifest). DWORD overrides under the same registry key (such as `HARDWARECURSOR` or `D3D12SWAPCHAIN`) take precedence over the XML.
