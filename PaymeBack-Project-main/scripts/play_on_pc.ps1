#requires -Version 5.1
<#
.SYNOPSIS
    Install and launch the local XAPK on a Windows Android emulator (x86_64 + ARM translation).

.DESCRIPTION
    Everything this script writes stays inside the project folder:
      - emulator stdout/stderr  -> analysis\emulator_run.out / .err
      - emulator temp files     -> .tmp\
      - logcat capture          -> analysis\logcat_session.log

.PARAMETER Avd
    AVD name to boot when no emulator is already connected (default: Medium_Phone_API_37.0).

.PARAMETER Headless
    Boot the emulator without a window.

.PARAMETER NoStart
    Do not start the emulator; require an already-connected device/emulator.

.PARAMETER BootTimeoutSec
    Seconds to wait for sys.boot_completed (default: 300).

.PARAMETER ShowLog
    Dump the last 400 logcat lines for the app after launching.

.PARAMETER AccelOff
    Boot the x86_64 AVD under QEMU TCG software emulation (no hardware acceleration, no
    Administrator rights needed). Works with -gpu swiftshader_indirect only: the emulator
    segfaults on host/auto GPU under TCG and on any explicit -cores value, so this mode
    forces SwiftShader, skips -cores and waits up to 1800 s for boot by default. Very slow.
#>
param(
    [string]$Avd = 'Medium_Phone_API_37.0',
    [switch]$Headless,
    [switch]$NoStart,
    [int]$BootTimeoutSec = 300,
    [switch]$ShowLog,
    [string]$Gpu = 'host',
    [int]$MemoryMB = 4096,
    [int]$Cores = 0,
    [switch]$AccelOff
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
$Tmp = Join-Path $Root '.tmp'
$Analysis = Join-Path $Root 'analysis'
$XapkDir = Join-Path $Root 'extracted\xapk'
$Package = 'net.apex_designs.pb3'
$Activity = "$Package/$Package.PaybackActivity"

New-Item -ItemType Directory -Force -Path $Tmp, $Analysis | Out-Null

function Find-Sdk {
    foreach ($candidate in @($env:ANDROID_HOME, $env:ANDROID_SDK_ROOT, (Join-Path $env:LOCALAPPDATA 'Android\Sdk'))) {
        if ($candidate -and (Test-Path (Join-Path $candidate 'platform-tools\adb.exe'))) { return $candidate }
    }
    throw 'Android SDK not found. Set ANDROID_HOME or install the Android SDK platform-tools.'
}

$Sdk = Find-Sdk
$Adb = Join-Path $Sdk 'platform-tools\adb.exe'
$Emulator = Join-Path $Sdk 'emulator\emulator.exe'

function Get-ConnectedSerial {
    $lines = & $Adb devices 2>$null | Select-Object -Skip 1
    foreach ($line in $lines) {
        if ($line -match '^(\S+)\s+device$') { return $Matches[1] }
    }
    return $null
}

$serial = Get-ConnectedSerial

if (-not $serial) {
    if ($NoStart) { throw '-NoStart was given but no device/emulator is connected.' }

    # Hardware acceleration is mandatory on Windows x86_64 for an x86_64 AVD, unless
    # -AccelOff explicitly asks for QEMU TCG software emulation.
    $useTcg = [bool]$AccelOff
    if ($useTcg) {
        Write-Host 'Software emulation mode (-AccelOff): no hardware acceleration; boot and frame rate will be slow.' -ForegroundColor Yellow
    } else {
        $accelOut = (& $Emulator -accel-check 2>&1 | Out-String)
        $accelOk = ($LASTEXITCODE -eq 0) -and ($accelOut -notmatch 'not installed')
        if (-not $accelOk) {
            Write-Host 'Hardware acceleration is not available for the Android emulator.' -ForegroundColor Red
            Write-Host $accelOut.Trim()
            Write-Host ''
            Write-Host 'Starting the one-click helper scripts\enable_emulator_accel.cmd (accept the UAC prompt)...'
            $helper = Join-Path $PSScriptRoot 'enable_emulator_accel.cmd'
            if (Test-Path $helper) {
                & $helper
            } else {
                Write-Host 'Helper not found; enable Windows Hypervisor Platform manually:' -ForegroundColor Yellow
                Write-Host '  dism /online /enable-feature /featurename:HypervisorPlatform /all /norestart   (admin, then reboot)'
            }
            Write-Host ''
            Write-Host 'After the helper finishes (reboot if it enabled Windows Hypervisor Platform), run play_on_pc.cmd again.'
            Write-Host 'Without Administrator rights, run: play_on_pc.cmd -AccelOff   (TCG software emulation, slow)'
            exit 2
        }
    }

    # Performance: host GPU (GTX 1650 through the emulator's gfxstream/ANGLE path),
    # 4 GB guest RAM for the large asset packs, and the AVD's own core count unless
    # -Cores is given explicitly.
    if ($useTcg) {
        # Verified on emulator 37.2.13: under -accel off the host/auto GPU paths and any
        # explicit -cores crash qemu with an access violation; SwiftShader plus the AVD's
        # configured core count boots.
        $emuArgs = @('-avd', $Avd, '-no-boot-anim', '-no-snapshot-load', '-accel', 'off', '-gpu', 'swiftshader_indirect')
        if (-not $PSBoundParameters.ContainsKey('BootTimeoutSec')) { $BootTimeoutSec = 1800 }
    } else {
        $emuArgs = @('-avd', $Avd, '-gpu', $Gpu, '-no-boot-anim', '-no-snapshot-load')
        if ($Cores -gt 0) { $emuArgs += @('-cores', "$Cores") }
    }
    if ($MemoryMB -gt 0) { $emuArgs += @('-memory', "$MemoryMB") }
    if ($Headless) { $emuArgs += @('-no-window', '-no-audio') }

    $env:TMP = $Tmp
    $env:TEMP = $Tmp
    $outLog = Join-Path $Analysis 'emulator_run.out'
    $errLog = Join-Path $Analysis 'emulator_run.err'
    Write-Host "Starting emulator '$Avd' (logs: $outLog)..."
    try {
        Start-Process -FilePath $Emulator -ArgumentList $emuArgs -WorkingDirectory $Root `
            -RedirectStandardOutput $outLog -RedirectStandardError $errLog -WindowStyle Minimized | Out-Null
    } catch {
        # Start-Process throws "Key already added" when the environment block carries
        # case-duplicate names (e.g. HTTPS_PROXY and https_proxy from a Git Bash parent).
        # Process.Start inherits the block as-is; logs are not redirected in this path.
        $argLine = ($emuArgs | ForEach-Object { if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ } }) -join ' '
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $Emulator
        $psi.Arguments = $argLine
        $psi.WorkingDirectory = $Root
        $psi.UseShellExecute = $false
        [System.Diagnostics.Process]::Start($psi) | Out-Null
        Write-Host 'Note: Start-Process failed (duplicate-case environment variable); emulator started via Process.Start without log redirection.' -ForegroundColor Yellow
    }

    $deadline = (Get-Date).AddSeconds($BootTimeoutSec)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Seconds 3
        $serial = Get-ConnectedSerial
        if ($serial) {
            $booted = (& $Adb -s $serial shell getprop sys.boot_completed 2>$null | Out-String).Trim()
            if ($booted -eq '1') { break }
        }
    }
    if (-not $serial -or ((& $Adb -s $serial shell getprop sys.boot_completed 2>$null | Out-String).Trim() -ne '1')) {
        Write-Host 'Emulator did not finish booting in time. See analysis\emulator_run.out/.err.' -ForegroundColor Red
        exit 3
    }
}

Write-Host "Using device: $serial"

$bridge = (& $Adb -s $serial shell getprop ro.dalvik.vm.native.bridge 2>$null | Out-String).Trim()
$abilist = (& $Adb -s $serial shell getprop ro.product.cpu.abilist 2>$null | Out-String).Trim()
Write-Host "native.bridge=$bridge"
Write-Host "abilist=$abilist"
if ($abilist -notmatch 'arm64-v8a') {
    Write-Warning 'This image does not advertise arm64-v8a; the arm64-only game will not run on it.'
}

if (-not (Test-Path $XapkDir)) { throw "Missing $XapkDir. Run scripts\extract_local.ps1 first." }
$apks = @(Join-Path $XapkDir "$Package.apk")
if (-not (Test-Path $apks[0])) { throw "Base APK not found under $XapkDir." }
$apks += Get-ChildItem -Path $XapkDir -Filter 'config.*.apk' | Sort-Object Name | ForEach-Object { $_.FullName }
Write-Host "Installing $($apks.Count) APK splits (base + config)..."

$installOut = & $Adb -s $serial install-multiple -r @apks 2>&1 | Out-String
Write-Host $installOut.Trim()
if ($installOut -notmatch 'Success') {
    if ($installOut -match 'INSTALL_FAILED_UPDATE_INCOMPATIBLE') {
        Write-Host 'A different-signature copy is installed. Uninstall it and retry:' -ForegroundColor Yellow
        Write-Host "  & '$Adb' -s $serial uninstall $Package"
    }
    exit 4
}

& $Adb -s $serial logcat -c 2>$null
Write-Host "Launching $Activity ..."
$launchOut = & $Adb -s $serial shell am start -W -n $Activity 2>&1 | Out-String
Write-Host $launchOut.Trim()

# The title is wrapped with Google Play PairIP: on a sideloaded install (or without a
# signed-in Play account) com.pairip.licensecheck.LicenseActivity fails the check and the
# process exits with status 0 a couple of seconds after start. Detect that and say so.
Start-Sleep -Seconds 3
$gamePid = (& $Adb -s $serial shell pidof $Package 2>$null | Out-String).Trim()
if (-not $gamePid) {
    $licenseLog = (& $Adb -s $serial logcat -d -v brief 2>$null | Select-String -Pattern 'LicenseClient|pairip' | Select-Object -First 3 | Out-String).Trim()
    Write-Host ''
    Write-Host 'The game process is not running 3 s after launch.' -ForegroundColor Yellow
    if ($licenseLog) {
        Write-Host 'PairIP license check failed (sideloaded install or no signed-in Google Play account):' -ForegroundColor Yellow
        Write-Host $licenseLog
        Write-Host 'Sign in to Google Play on the emulator with an account that owns the title, then install it from Play (or launch the native runtime with play_native.cmd, which bypasses the Java license activity).'
    } else {
        Write-Host 'Check analysis\logcat_session.log for the reason.' -ForegroundColor Yellow
    }
}

$logFile = Join-Path $Analysis 'logcat_session.log'
& $Adb -s $serial logcat -d -v time > $logFile 2>$null
Write-Host "Logcat snapshot saved to $logFile"
if ($ShowLog) {
    & $Adb -s $serial logcat -d -v time -t 400 | Select-Object -Last 400
}
Write-Host 'Use the emulator window (mouse = touch). To stop: adb emu kill'
