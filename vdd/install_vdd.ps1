param(
    [switch]$Reinstall
)

$ErrorActionPreference = 'Stop'

# Inno Setup is a 32-bit process, so the installer (and any 32-bit shell) starts
# this script with 32-bit PowerShell. There %SystemRoot%\System32 is redirected
# to SysWOW64, where pnputil.exe does not exist, and the driver store cannot be
# written correctly. Re-launch under 64-bit PowerShell through Sysnative (the
# alias that is only visible to 32-bit processes) and forward the exit code.
if (-not [Environment]::Is64BitProcess) {
    $ps64 = Join-Path $env:SystemRoot 'Sysnative\WindowsPowerShell\v1.0\powershell.exe'
    if (-not (Test-Path -LiteralPath $ps64 -PathType Leaf)) {
        Write-Host 'VDD installation failed: 64-bit PowerShell is required.' -ForegroundColor Red
        exit 1
    }
    $forward = @()
    if ($Reinstall) { $forward += '-Reinstall' }
    & $ps64 -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $PSCommandPath @forward
    exit $LASTEXITCODE
}

$root = $PSScriptRoot
$logPath = Join-Path $root 'install_log.txt'
$transcribing = $false
$exitCode = 0
# The driver reads HKLM\SOFTWARE\MikeTheTech\VirtualDisplayDriver\VDDPATH
# (a directory) and falls back to C:\VirtualDisplayDriver; Mivara's sender
# mirrors that lookup. Point VDDPATH at the directory below unless the user
# already configured another absolute path.
$VddRegistryKey = 'HKLM:\SOFTWARE\MikeTheTech\VirtualDisplayDriver'

function Invoke-Native {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter(Mandatory = $true)][string[]]$NativeArgs,
        [int[]]$AllowedExitCodes = @(0)
    )
    & $FilePath @NativeArgs
    if ($AllowedExitCodes -notcontains $LASTEXITCODE) {
        throw "$FilePath failed with exit code $LASTEXITCODE"
    }
}

function Get-MivaraVddDevice {
    return @(Get-PnpDevice -ErrorAction SilentlyContinue |
        Where-Object { $_.HardwareID -contains 'Root\MttVDD' -or $_.HardwareID -contains 'MttVDD' })
}

function Get-VddSettingsDirectory {
    $value = $null
    if (Test-Path -LiteralPath $VddRegistryKey) {
        try {
            $value = (Get-ItemProperty -LiteralPath $VddRegistryKey -Name 'VDDPATH' -ErrorAction Stop).VDDPATH
        } catch { }
    }
    if ($value -and ($value -match '^[A-Za-z]:[\\/]')) {
        return ($value -replace '[\\/]+$', '')
    }
    return (Join-Path $env:SystemRoot 'System32\drivers\UMDF')
}

function Initialize-VddSettings {
    param(
        [Parameter(Mandatory = $true)][string]$Source,
        [Parameter(Mandatory = $true)][string]$Directory
    )
    if (-not (Test-Path -LiteralPath $Directory -PathType Container)) {
        New-Item -ItemType Directory -Path $Directory -Force | Out-Null
    }

    # Make the driver and Mivara agree on where vdd_settings.xml lives.
    $current = $null
    if (Test-Path -LiteralPath $VddRegistryKey) {
        try {
            $current = (Get-ItemProperty -LiteralPath $VddRegistryKey -Name 'VDDPATH' -ErrorAction Stop).VDDPATH
        } catch { }
    }
    if (-not ($current -and ($current -match '^[A-Za-z]:[\\/]'))) {
        if (-not (Test-Path -LiteralPath $VddRegistryKey)) {
            New-Item -Path $VddRegistryKey -Force | Out-Null
        }
        New-ItemProperty -LiteralPath $VddRegistryKey -Name 'VDDPATH' -Value $Directory -PropertyType String -Force | Out-Null
        Write-Output "Registered VDD settings path (VDDPATH): $Directory"
    } else {
        Write-Output "Keeping existing VDD settings path (VDDPATH): $current"
    }

    $target = Join-Path $Directory 'vdd_settings.xml'
    if (-not (Test-Path -LiteralPath $target -PathType Leaf)) {
        Copy-Item -LiteralPath $Source -Destination $target
        Write-Output "Installed default settings: $target"
        return
    }
    Write-Output "Keeping existing settings: $target"

    # Legacy 25.7.23 x86 XML has HardwareCursor=true but none of the cursor
    # caps; the driver reads absent integers as -1 (0xFFFFFFFF as UINT), which
    # IddCx can reject. Add the missing keys without touching user values.
    $bytes = [System.IO.File]::ReadAllBytes($target)
    $isUtf16 = $bytes.Length -ge 2 -and
        (($bytes[0] -eq 0xFF -and $bytes[1] -eq 0xFE) -or
         ($bytes[0] -eq 0xFE -and $bytes[1] -eq 0xFF))
    if ($isUtf16) {
        Write-Output "Settings are UTF-16; skipping automatic setting normalization: $target"
        return
    }
    $text = [System.IO.File]::ReadAllText($target, [System.Text.Encoding]::UTF8)
    $required = [ordered]@{
        AlphaCursorSupport = 'true'
        CursorMaxX = '128'
        CursorMaxY = '128'
        XorCursorSupportLevel = '2'
        ColourFormat = 'RGB'
    }
    $add = ''
    foreach ($name in $required.Keys) {
        if ($text -notmatch ('<' + [regex]::Escape($name) + '\b')) {
            $add += "    <$name>$($required[$name])</$name>`r`n"
        }
    }
    if ($add) {
        $close = $text.LastIndexOf('</vdd_settings>')
        if ($close -lt 0) {
            Write-Warning "Settings file has no closing vdd_settings tag: $target"
            return
        }
        $updated = $text.Substring(0, $close) + $add + $text.Substring($close)
        [System.IO.File]::WriteAllText($target, $updated, (New-Object System.Text.UTF8Encoding($false)))
        Write-Output "Added missing cursor/colour settings to $target"
    }
}

function Get-PackagedDriverVersion {
    param([Parameter(Mandatory = $true)][string]$InfPath)
    foreach ($line in @(Get-Content -LiteralPath $InfPath -ErrorAction SilentlyContinue)) {
        if ($line -match '^\s*DriverVer\s*=\s*[^,]+,\s*([0-9]+(?:\.[0-9]+){1,3})\s*$') {
            return $Matches[1]
        }
    }
    return $null
}

function Get-InstalledDriverVersion {
    param([Parameter(Mandatory = $true)][object[]]$Devices)
    if ($Devices.Count -eq 0) { return $null }
    $instanceId = $Devices[0].InstanceId
    try {
        $prop = Get-PnpDeviceProperty -InstanceId $instanceId -KeyName 'DEVPKEY_Device_DriverVersion' -ErrorAction Stop
        if ($prop -and $prop.Data) { return [string]$prop.Data }
    } catch { }
    try {
        $devKey = "HKLM:\SYSTEM\CurrentControlSet\Enum\$instanceId"
        $drvRef = (Get-ItemProperty -LiteralPath $devKey -Name 'Driver' -ErrorAction Stop).Driver
        $ver = (Get-ItemProperty -LiteralPath "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$drvRef" -Name 'DriverVersion' -ErrorAction Stop).DriverVersion
        if ($ver) { return [string]$ver }
    } catch { }
    return $null
}

function Test-VersionNewer {
    param([string]$Candidate, [string]$Installed)
    if (-not $Candidate -or -not $Installed) { return $false }
    try {
        return ([version]$Candidate).CompareTo([version]$Installed) -gt 0
    } catch {
        return $false
    }
}

try {
    try {
        Start-Transcript -Path $logPath -Force -ErrorAction Stop | Out-Null
        $transcribing = $true
    } catch {
        Write-Warning "Cannot write install transcript: $($_.Exception.Message)"
    }

    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Administrator privileges are required. Run this script from an elevated PowerShell.'
    }

    $arch = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64' -or $env:PROCESSOR_ARCHITEW6432 -eq 'ARM64') { 'ARM64' } else { 'x86' }
    # Upstream 26.12.3 has open reports of installing without exposing a
    # virtual monitor on Windows 10 (build 19045); 25.7.23 is verified there.
    # Keep Windows 10 on the legacy driver package and use 26.12.3 on Windows 11.
    $osBuild = [int][Environment]::OSVersion.Version.Build
    $legacyDriver = $osBuild -lt 22000
    $driverRoot = if ($legacyDriver) { Join-Path $root 'SignedDrivers\win10' } else { Join-Path $root 'SignedDrivers' }
    $drv = Join-Path $driverRoot "$arch\VDD"
    if ($legacyDriver) {
        Write-Output "Windows build ${osBuild}: selecting the Windows 10-compatible 25.7.23 driver package."
    } else {
        Write-Output "Windows build ${osBuild}: selecting the 26.12.3 driver package."
    }
    $inf = Join-Path $drv 'MttVDD.inf'
    $settingsSource = Join-Path $drv 'vdd_settings.xml'
    $devcon = Join-Path $root 'Dependencies\devcon.exe'
    $pnputil = Join-Path $env:SystemRoot 'System32\pnputil.exe'
    $settingsDir = Get-VddSettingsDirectory
    foreach ($required in @($inf, $settingsSource, $devcon, $pnputil)) {
        if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
            throw "Required installation file is missing: $required"
        }
    }
    $packagedVersion = Get-PackagedDriverVersion -InfPath $inf

    # A present device means the driver is already installed: leave it alone
    # when it is current, unless the installer asked for a reinstall (task
    # "reinstallvdd") or the device reports a failed driver load. A newer
    # bundled driver (compare INF DriverVer with the device's DriverVersion)
    # is updated in place instead. Re-running the whole install on an
    # up-to-date device is what made pnputil exit with 259 before.
    $devices = @(Get-MivaraVddDevice)
    $broken = @($devices | Where-Object {
        $_.Problem -eq 'CM_PROB_FAILED_INSTALL' -or $_.Problem -eq 'CM_PROB_FAILED_POST_START'
    })
    if ($devices.Count -gt 0 -and -not $Reinstall -and $broken.Count -eq 0) {
        $installedVersion = Get-InstalledDriverVersion -Devices $devices
        if (-not (Test-VersionNewer -Candidate $packagedVersion -Installed $installedVersion)) {
            Write-Output '=== MttVDD is already installed and up to date; leaving the driver and device untouched ==='
            Write-Output 'Select "Force reinstall virtual display driver" in the installer to force a reinstall.'
            Initialize-VddSettings -Source $settingsSource -Directory $settingsDir
            $devices | Format-Table -AutoSize Status, Class, FriendlyName, InstanceId | Out-String | Write-Output
            return
        }
        Write-Output "=== Updating MttVDD driver: installed $installedVersion -> packaged $packagedVersion ==="
    }

    Write-Output '=== 1. Configure the settings directory and vdd_settings.xml ==='
    Initialize-VddSettings -Source $settingsSource -Directory $settingsDir

    Write-Output "=== 2. Add the $arch driver package to the driver store ==="
    # Import only (no /install).  With /install, pnputil returns 259 when no
    # device was updated -- either because the device does not exist yet or
    # because it is already on the newest driver -- which is not a failure.
    Invoke-Native -FilePath $pnputil -NativeArgs @('/add-driver', $inf) -AllowedExitCodes @(0, 259)

    Write-Output '=== 3. Create or update the Root\MttVDD device ==='
    $allDisabled = $false
    if ($devices.Count -eq 0) {
        Invoke-Native -FilePath $devcon -NativeArgs @('install', $inf, 'Root\MttVDD')
    } else {
        $allDisabled = (@($devices | Where-Object { $_.Problem -ne 'CM_PROB_DISABLED' }).Count -eq 0)
        # An active display can hold the driver or block the update; disable
        # it first (Mivara leaves the device disabled outside extend sessions).
        foreach ($active in @($devices | Where-Object { $_.Status -eq 'OK' })) {
            Write-Output "Disabling $($active.InstanceId) before updating the driver."
            Invoke-Native -FilePath $pnputil -NativeArgs @('/disable-device', $active.InstanceId) -AllowedExitCodes @(0, 259)
        }
        if ($Reinstall) {
            Write-Output 'Reinstalling the driver on the existing MttVDD device.'
        } else {
            Write-Output 'Updating the existing MttVDD device to the packaged driver.'
        }
        Invoke-Native -FilePath $devcon -NativeArgs @('update', $inf, 'Root\MttVDD')
    }

    Write-Output '=== 4. Scan and verify the device ==='
    Invoke-Native -FilePath $pnputil -NativeArgs @('/scan-devices') -AllowedExitCodes @(0, 259)
    $device = $null
    foreach ($attempt in 1..15) {
        $device = @(Get-MivaraVddDevice)
        if ($device.Count -gt 0) { break }
        Start-Sleep -Milliseconds 500
    }
    if ($device.Count -eq 0) {
        throw 'The driver package was processed, but no Root\MttVDD device was found.'
    }
    if ($allDisabled) {
        foreach ($nowActive in @($device | Where-Object { $_.Status -eq 'OK' })) {
            Write-Output "Leaving $($nowActive.InstanceId) disabled, as it was before the update."
            Invoke-Native -FilePath $pnputil -NativeArgs @('/disable-device', $nowActive.InstanceId) -AllowedExitCodes @(0, 259)
        }
        if (@($device | Where-Object { $_.Status -eq 'OK' }).Count -gt 0) {
            Start-Sleep -Milliseconds 300
            $device = @(Get-MivaraVddDevice)
        }
    }
    $installedAfter = Get-InstalledDriverVersion -Devices $device
    if ($packagedVersion -and $installedAfter -and
        (Test-VersionNewer -Candidate $packagedVersion -Installed $installedAfter)) {
        throw "The driver update did not take effect: device reports $installedAfter, package is $packagedVersion."
    }
    if ($installedAfter) {
        Write-Output "Installed MttVDD driver version: $installedAfter"
    }
    $device | Format-Table -AutoSize Status, Class, FriendlyName, InstanceId | Out-String | Write-Output
    Write-Output 'Mivara virtual display driver installation completed.'
} catch {
    $exitCode = 1
    Write-Host ''
    Write-Host "VDD installation failed: $($_.Exception.Message)" -ForegroundColor Red
    Write-Host "Installation log: $logPath"
} finally {
    if ($transcribing) {
        try { Stop-Transcript | Out-Null } catch { Write-Warning $_.Exception.Message }
    }
}

exit $exitCode
