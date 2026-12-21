# Playing the title on this PC

The package in `extracted/xapk/` is an **arm64-v8a Android game** (custom C++ engine, Google GameActivity,
Vulkan, OpenSLES). It cannot run natively on Windows, and the `loader/` bootstrap in this repo is only an
analysis harness (no ARM64 execution backend). The working path on this PC is the Android emulator with ARM
translation.

Full evidence and reasoning: [`analysis/playability.md`](analysis/playability.md).

## 1. Enable emulator hardware acceleration (one-time, needs Administrator)

The installed AVD (`Medium_Phone_API_37.0`, x86_64 + `libndk_translation`) is ready, but Windows currently has
no hypervisor for the emulator. Pick one:

- **Windows Hypervisor Platform** — Administrator terminal, then reboot:
  `dism /online /enable-feature /featurename:HypervisorPlatform /all /norestart`
- **AEHD** — in Android Studio SDK Manager install *Android Emulator hypervisor driver*, then run
  `%LOCALAPPDATA%\Android\Sdk\extras\google\Android_Emulator_Hypervisor_Driver\silent_install.bat` as
  Administrator (no reboot needed).
- Or skip the SDK emulator entirely and use a third-party x86_64 emulator with ARM translation
  (BlueStacks 5, GameLoop, LDPlayer 9) to install `Payback+3_3.0.4_APKPure.xapk` directly.

## 2. Run the pipeline

Double-click `play_on_pc.cmd` (or `powershell -ExecutionPolicy Bypass -File scripts\play_on_pc.ps1`).

It boots the AVD, checks `ro.dalvik.vm.native.bridge`, installs the base + 19 config splits with
`adb install-multiple`, launches `net.apex_designs.pb3/.PaybackActivity` and saves a logcat snapshot to
`analysis/logcat_session.log`. Emulator temp files and logs stay under `.tmp\` and `analysis\`.

Options: `-Avd <name>`, `-Headless`, `-NoStart`, `-BootTimeoutSec 600`, `-ShowLog`.

If the script exits with code 2, hardware acceleration is still missing: it prints the exact commands above.

## Alternative: native user-mode prototype (experimental, not playable)

`runtime/a64runtime.py` runs the title's real aarch64 engine code directly on the PC CPU with Unicorn 2.1.4
(no emulator, no VM). It executes `.init_array`, `JNI_OnLoad`, `initializeNativeCode`, the GameActivity
lifecycle and the engine's start-up (asset phrases, audio attempt) but stops at Vulkan: there is no Vulkan
implementation, the engine reports `ANDROID_ShowUnsupportedDevice` and parks in `sleep(1)`. It is an analysis
tool, not a way to play. Details: [`analysis/native-runtime.md`](analysis/native-runtime.md).
