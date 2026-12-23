@echo off
setlocal EnableExtensions
rem One-click helper to enable hardware acceleration for the Android emulator.
rem
rem   enable_emulator_accel.cmd           check, then request UAC elevation
rem   enable_emulator_accel.cmd --check   check only, never elevates
rem
rem When acceleration is missing this script re-launches itself elevated and:
rem   1. installs the Android Emulator Hypervisor Driver (AEHD) if it is present
rem      under the SDK (no reboot needed), otherwise
rem   2. enables the Windows Hypervisor Platform feature with DISM (reboot needed).
rem After success, run play_on_pc.cmd to boot the AVD and install the title.

set "MODE=%~1"
set "SDK=%ANDROID_HOME%"
if not defined SDK set "SDK=%ANDROID_SDK_ROOT%"
if not defined SDK set "SDK=%LOCALAPPDATA%\Android\Sdk"
set "EMU=%SDK%\emulator\emulator.exe"
set "AEHD=%SDK%\extras\google\Android_Emulator_Hypervisor_Driver\silent_install.bat"
set "REPORT=%TEMP%\pb_accel_check.txt"

if not exist "%EMU%" (
  echo Android emulator not found under "%SDK%".
  echo Set ANDROID_HOME or install the Android SDK emulator package.
  exit /b 1
)

"%EMU%" -accel-check > "%REPORT%" 2>&1
set "ACCEL_RC=%ERRORLEVEL%"

if "%ACCEL_RC%"=="0" (
  echo Hardware acceleration is available.
  type "%REPORT%"
  exit /b 0
)

echo Hardware acceleration is NOT available yet:
type "%REPORT%"
if /i "%MODE%"=="--check" exit /b 2

if /i "%MODE%"=="--elevated" goto :elevated

echo.
echo Requesting Administrator privileges ^(UAC prompt^)...
powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath '%~f0' -ArgumentList '--elevated' -Verb RunAs"
if errorlevel 1 (
  echo Elevation was cancelled or failed. Right-click this file and choose "Run as administrator".
  exit /b 1
)
echo An elevated window is running the setup. Follow its instructions there.
exit /b 0

:elevated
echo.
if not exist "%AEHD%" (
  echo Downloading the Android Emulator Hypervisor Driver package...
  powershell -NoProfile -ExecutionPolicy Bypass -Command "$dst = '%SDK%\extras\google\Android_Emulator_Hypervisor_Driver'; New-Item -ItemType Directory -Force -Path $dst | Out-Null; $zip = Join-Path $env:TEMP 'aehd-windows_v2.2.zip'; Invoke-WebRequest -UseBasicParsing -Uri 'https://dl.google.com/android/repository/aehd-windows_v2.2.zip' -OutFile $zip; Expand-Archive -LiteralPath $zip -DestinationPath $dst -Force"
)
if exist "%AEHD%" (
  echo Installing the Android Emulator Hypervisor Driver from "%AEHD%"...
  call "%AEHD%"
  if not errorlevel 1 (
    "%EMU%" -accel-check > "%REPORT%" 2>&1
    if "%ERRORLEVEL%"=="0" (
      echo.
      echo Hardware acceleration is now available. Run play_on_pc.cmd to start the emulator.
      exit /b 0
    )
  )
  echo AEHD install did not enable acceleration; falling back to Windows Hypervisor Platform.
)

echo Enabling the Windows Hypervisor Platform feature ^(DISM^)...
dism /online /enable-feature /featurename:HypervisorPlatform /all /norestart
if errorlevel 1 (
  echo DISM failed. You can also install "Android Emulator hypervisor driver" from Android Studio SDK Manager.
  pause
  exit /b 1
)

echo.
echo Windows Hypervisor Platform was enabled. RESTART Windows, then run play_on_pc.cmd.
pause
exit /b 0
