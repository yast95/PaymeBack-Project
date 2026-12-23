# Playing the title on this PC

The package in `extracted/xapk/` is an **arm64-v8a Android game** (custom C++ engine, Google GameActivity,
Vulkan, OpenSLES). It cannot run natively on Windows, and the `loader/` bootstrap in this repo is only an
analysis harness (no ARM64 execution backend). The working path on this PC is the Android emulator with ARM
translation.

Full evidence and reasoning: [`analysis/playability.md`](analysis/playability.md).

## 1. Enable emulator hardware acceleration (one-time, needs Administrator)

The installed AVD (`Medium_Phone_API_37.0`, x86_64 + `libndk_translation`) is ready, but Windows currently has
no hypervisor for the emulator (`HypervisorPresent: False`, no `aehd`/`gvm` driver service,
`emulator -accel-check` returns `accel: 11 — Unable to open AEHD device: ERROR_ACCESS_DENIED`). This is the
only route to 10-30 fps on this PC: the native Unicorn runtime is CPU-translation bound (a hold profile
shows ~88% of wall time inside Unicorn's TCG engine and only ~10% in Python shims/bridge, so removing all
Python overhead would gain at most ~1.1x).

**Already prepared:** the Android Emulator Hypervisor Driver 2.2.0 package (`aehd-windows_v2.2.zip` from
`dl.google.com/android/repository`) is downloaded and extracted to
`%LOCALAPPDATA%\Android\Sdk\extras\google\Android_Emulator_Hypervisor_Driver\` (`aehd.Inf`, `aehd.Sys`,
`aehd.cat`, `silent_install.bat`). Everything except the driver install itself is done.

**One-click helper:** just run `play_on_pc.cmd` - if acceleration is missing it starts
`scripts\enable_emulator_accel.cmd` automatically (accept the UAC prompt). The elevated helper installs AEHD
from the SDK folder (no reboot; it downloads the zip first if the folder is empty) or, if AEHD does not
enable acceleration, enables the Windows Hypervisor Platform feature with DISM (reboot required).
`scripts\enable_emulator_accel.cmd --check` only reports the current state without elevating.
After it succeeds, run `play_on_pc.cmd` again.

Why this cannot be automated from an unelevated shell: the current Windows account is not a member of
Administrators (`IsInRole(Administrator) = False`, medium integrity level), and both AEHD installation and
`dism` require an Administrator token. There is no code path around that.

For maximum frame rate the launcher starts the emulator with `-gpu host` (host GTX 1650 through the
emulator's GPU path), `-memory 4096` (the asset packs need more than the AVD's 2 GB) and the AVD's own
core count. Override with `-Gpu auto|software`, `-MemoryMB <n>` or `-Cores <n>`.

**Software fallback (`-AccelOff`) does not boot.** Without a hypervisor the emulator only stays up with
`-accel off -gpu swiftshader_indirect -memory 4096`: host/auto GPU and any explicit `-cores` crash qemu,
and the surviving process registers `emulator-5554 offline` with adb but never runs a vCPU (qemu idles at
~0.7 s CPU in 160 s, no kernel output with `-show-kernel`, same with `-qemu -accel tcg`). `play_on_pc.ps1
-AccelOff` wires this up for diagnostics, not as a playable mode.

Manual alternatives:

- **Windows Hypervisor Platform** — Administrator terminal, then reboot:
  `dism /online /enable-feature /featurename:HypervisorPlatform /all /norestart`
- **AEHD** — run
  `%LOCALAPPDATA%\Android\Sdk\extras\google\Android_Emulator_Hypervisor_Driver\silent_install.bat` as
  Administrator (no reboot needed; the package is already staged).
- Or skip the SDK emulator entirely and use a third-party x86_64 emulator with ARM translation
  (BlueStacks 5, GameLoop, LDPlayer 9) to install `Payback+3_3.0.4_APKPure.xapk` directly.

## 2. Run the pipeline

Double-click `play_on_pc.cmd` (or `powershell -ExecutionPolicy Bypass -File scripts\play_on_pc.ps1`).

It boots the AVD, checks `ro.dalvik.vm.native.bridge`, installs the base + 19 config splits with
`adb install-multiple`, launches `net.apex_designs.pb3/.PaybackActivity` and saves a logcat snapshot to
`analysis/logcat_session.log`. Emulator temp files and logs stay under `.tmp\` and `analysis\`.

Options: `-Avd <name>`, `-Headless`, `-NoStart`, `-BootTimeoutSec 600`, `-ShowLog`, `-Gpu`, `-MemoryMB`,
`-Cores`, `-AccelOff` (TCG diagnostic mode, does not boot).

If the script exits with code 2, hardware acceleration is still missing: it prints the exact commands above.

## Alternative: native user-mode runtime + Vulkan bridge (interactive prototype)

`runtime/a64runtime.py` runs the title's real aarch64 engine code directly on the PC CPU with Unicorn 2.1.4
(no emulator, no VM) and, with `--enable-vk-bridge`, translates its Vulkan calls to the host GPU through
`runtime/vk_bridge/vk_bridge.dll` (98 handlers = 100% of the 93 imported `vk*` symbols, ASTC textures
decoded to RGBA8 on the CPU). It executes `.init_array`, `JNI_OnLoad`, `initializeNativeCode`, the
GameActivity lifecycle, the engine's complete graphics initialisation (938 graphics + 34 compute
pipelines, swapchain acquire/present) and then keeps the guest threads running in a real Win32 window.

```
play_native.cmd                 window visible until you close it (or Ctrl+C)
play_native.cmd --hold 60       run 60 seconds then exit
play_native.cmd --autotouch     also inject a synthetic tap every 5 seconds
```

or directly:

```
py -3 runtime\a64runtime.py --call all --timeout 900 --enable-vk-bridge --show-window --hold 0
```

(`python` in a PowerShell prompt on this PC is a 0-byte Windows Store stub; use `py -3`, `play_native.cmd`
or an explicit interpreter path.) Needs `runtime\vk_bridge\vk_bridge.dll` (built by
`runtime\vk_bridge\build.bat`) and the local `extracted/` copy. Hand-written aarch64 import stubs for
the hot `libm` and `libc` entry points (`expf`, `sincosf`, `sinf`, `cosf`, `powf`, `memcpy`,
`memmove`, `memset`, `memcmp`, `strncmp`, `strlen`, `strcmp` in `runtime/arm64_stubs.py`, with a
cooperative yield gate so streamer threads keep time-slicing) cut start-up to about 43 s before the
hold begins; the window then accepts mouse (touch) and keyboard input and the guest heap is 2 GB, so
a 900 s hold completes without running out of memory. To record what the
engine actually renders, pass `--capture-dir DIR` (writes `vk_NNNN.bmp` from the presented swapchain
image via readback).

After ~150 s of streaming assets the engine enters its render loop and draws real frames into the
window (9 render passes / 9 presents with `vkCmdDraw`/`vkCmdDrawIndexed` in a 215 s hold), at roughly
one frame every 10-20 s of wall-clock time because every guest instruction is interpreted. The bridge
scales the engine's 2400x1080 viewport/scissor to fit the window, so the captured frames show the
engine's own loading screen (an orange gradient bar and spinner on a black background). `--capture-dir
DIR` saves those frames as BMPs; `PB_WINDOW_W`/`PB_WINDOW_H` and `PB_SURFACE_W`/`PB_SURFACE_H` can
override the window/surface size.

What it does not do yet: audio (OpenSLES unsupported), some compute-generated ASTC textures are
skipped, and most Java gameplay services (cloud save,
Play Games, billing, ads) return neutral values. So it is a working interactive prototype that renders
the engine's own frames and accepts input, not a complete playable session. Details and the remaining gaps:
[`analysis/native-runtime.md`](analysis/native-runtime.md), [`analysis/vk-bridge.md`](analysis/vk-bridge.md).
