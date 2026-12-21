# Playability log

## 2026-12-21 — first full playability pass (manual run)

- Input verified: `extracted/xapk/manifest.json` + SHA-256 recorded in `analysis/input.sha256`.
- Decompiled base APK with jadx 1.5.1 into `decompiled/base/` (12,988 Java files, 39 errors).
- Fingerprinted the package: custom C++ engine (`libpayback3.so`, aarch64) on Google GameActivity, Vulkan
  (`libvulkan.so`, SPIR-V shaders), OpenSLES audio, AAssetManager assets, Photon multiplayer; arm64-v8a only.
- Generated `analysis/elf_report.json` via `tools/elf_report.py` for the 10 native libraries.
- Verdict: not natively playable on Windows; the existing loader has no ARM64 backend and cannot run it.
- Viable path: installed AVD `Medium_Phone_API_37.0` (x86_64 image with `libndk_translation`, abilist
  `x86_64,arm64-v8a`) and the new `play_on_pc.cmd` pipeline (`adb install-multiple` of base + 19 splits,
  launch `net.apex_designs.pb3/.PaybackActivity`).
- Blocker found: emulator hardware acceleration missing (`emulator -accel-check` → accel 6, hypervisor driver
  not installed; `HypervisorPresent=False`; session not Administrator). Software `-accel off` boot fails with
  `x86_64 emulation may not work without hardware acceleration!` (`analysis/emulator_boot.out`).
- Next action (needs Administrator, outside project folder): enable Windows Hypervisor Platform or install
  AEHD, then run `play_on_pc.cmd`. Install/launch is not yet verified on a booted emulator.

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · manual decompile/playability pass, emulator pipeline, verdict

## 2026-12-21 — second pass: native user-mode aarch64 runtime prototype (no emulator)

- Built `runtime/a64runtime.py` on Unicorn Engine 2.1.4 (`tools/pylib`): manual ELF64 loader with RELA +
  Android RELR relative relocations (4,548) for `libpayback3.so` mapped at `0x40000000`, 354 import thunks,
  fake JavaVM/JNIEnv (233 slots), cooperative single-CPU pthread scheduler (mutexes, condvars, join, once,
  semaphores, cooperative sleep), real ALooper + pipe/eventfd emulation, AAsset/funopen/fopen stdio.
- Result of `python runtime\a64runtime.py --call all --timeout 25` (`analysis/native_runtime.log`):
  10/10 `.init_array` entries return; `JNI_OnLoad` returns `0x10006` and registers 21 + 24 natives;
  `initializeNativeCode` returns a handle and spawns `android_app_entry`; GameActivity lifecycle calls
  `setInputConnectionNative`, `onStartNative`, `onResumeNative`, `onSurfaceCreatedNative`,
  `onSurfaceChangedNative`, `onWindowFocusChangedNative`, `onWindowInsetsChangedNative` all return.
- Engine start-up inside `APP_CMD_INIT_WINDOW` runs: device_id file, `Phrases_data.dat` + `Phrases_main.dat`
  via AAssetManager + funopen, `ANDROID_ResetPhrases` + ~3,900 x `ANDROID_StorePhrase`, `slCreateEngine`
  reported unsupported (engine degrades, spawns a polling worker), then `vkCreateInstance`.
- Wall: Vulkan. Stub returns `VK_ERROR_INCOMPATIBLE_DRIVER (-9)`; engine error path calls
  `ANDROID_ShowUnsupportedDevice(I)V` on the activity and enters `while (1) sleep(1);` at `0x401131e0`
  (disassembly). No rendering, no audio, not playable; going further needs a Vulkan-on-host-GPU bridge
  (swapchain/surface, pipelines, descriptors, command buffers), then OpenSLES, input and Java callbacks.
- Run stats: 84 distinct import symbols / 288 calls (0 fell through to generic UNIMPL); 21 distinct JNIEnv
  calls / 15,837 calls. Details: `analysis/native-runtime.md`.

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · built the native user-mode aarch64 runtime prototype, traced engine start-up to the Vulkan blocker, documented results

## 2026-12-21 — third pass: isolated opt-in Vulkan bridge prototype

- Added `runtime/vk_bridge.py` (host `vulkan-1.dll` in-process, ctypes struct translation for the
  initial instance/device queries, hidden Win32 test window, Android->Win32 surface substitution,
  raw-argument logging + clean Vulkan errors for all other `vk*` calls).
- Wired only behind `runtime/a64runtime.py --enable-vk-bridge` (default off; module not imported when
  off). Flag-off run: normalised log identical to the previous baseline (253 lines, `vkCreateInstance`
  still returns -9, 84 import symbols / 288 calls).
- Flag-on run (`analysis/vk_bridge_run.log`): `vkCreateInstance` -> `VK_SUCCESS` (host instance with
  `VK_KHR_surface` + `VK_KHR_win32_surface`), `vkCreateAndroidSurfaceKHR` -> host
  `vkCreateWin32SurfaceKHR` on hidden window -> `VK_SUCCESS`, `vkEnumeratePhysicalDevices` x2 ->
  1 device (`NVIDIA GeForce GTX 1650`, host API 1.4.357). `VK_LAYER_KHRONOS_validation` unavailable on
  this host, skipped cleanly.
- First wall of the bridge prototype: `vkEnumerateDeviceExtensionProperties` (LR `0x4016f4c0`)
  not implemented -> `VK_ERROR_EXTENSION_NOT_PRESENT (-7)` -> engine calls
  `ANDROID_ShowUnsupportedDevice(I)V` and re-enters the `sleep(1)` fatal loop. Details:
  `analysis/vk-bridge.md`.

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · prototyped the opt-in Vulkan bridge, ran both modes and documented the new wall


## 2026-12-21 - fourth pass: native x64 Vulkan bridge DLL and next device/surface handlers

- Moved the bridge logic into `runtime/vk_bridge/vk_bridge.cpp` + `runtime/vk_bridge/build.bat`
  (`runtime/vk_bridge/vk_bridge.dll`, x64, built cleanly with MSVC 14.51; no Vulkan SDK required).
  `runtime/vk_bridge.py` loads the DLL and delegates every `vk*` call to `vkb_dispatch`, keeping
  the existing pure-Python ctypes implementation as automatic fallback when the DLL is missing
  or fails to load/init. `--enable-vk-bridge` remains off by default and `runtime/a64runtime.py`
  is unchanged apart from the existing opt-in hook.
- Added 17 translated entry points: the 8 instance/physical-device functions plus
  `vkEnumerateDeviceExtensionProperties`, `vkGetPhysicalDeviceSurfaceSupportKHR`,
  `vkGetPhysicalDeviceSurfaceCapabilitiesKHR`, `vkGetPhysicalDeviceSurfaceFormatsKHR`,
  `vkGetPhysicalDeviceSurfacePresentModesKHR`, `vkCreateDevice`, `vkGetDeviceQueue`,
  `vkGetDeviceProcAddr` and `vkGetInstanceProcAddr`. Proc-address queries return synthetic
  guest-space trampolines routed back through `vk_bridge.py`, never host pointers. Guest
  memory is accessed through Python read/write callbacks over the existing sparse Unicorn
  regions; no Unicorn remapping was needed.
- Flag-on run (`analysis/vk_bridge_run.log`): 20 `vk*` calls / 11 distinct functions. Engine
  reached host `vkCreateDevice` (`VK_SUCCESS`), requested device extensions
  `['VK_KHR_swapchain','VK_EXT_device_fault']`, queried queue families (5) and surface support
  (family 0 supported), and asked `vkGetDeviceProcAddr` for `vkGetDeviceFaultInfoEXT` once
  (synthetic trampoline `0x100024b0`).
- First wall: `vkGetPhysicalDeviceFormatProperties` (first call LR `0x4016fc78`, format `0x7a`;
  x4 total). Not implemented -> logs and returns void without writing `VkFormatProperties`;
  engine then calls `ANDROID_ShowUnsupportedDevice(I)V` and enters the `sleep(1)` fatal loop.
- Flag-off run: exit 0, 253 lines, no `[VKBRIDGE]`, `vkCreateInstance` still returns
  `VK_ERROR_INCOMPATIBLE_DRIVER (-9)`. Normalised log matches the baseline; only
  timing-dependent summary counts vary (84 distinct import symbols, 288-293 calls).
- Native self-test with synthetic sparse guest memory passed all 17 handlers, `VK_INCOMPLETE`
  short-buffer cases, pNext translation, synthetic proc addresses, unknown fallbacks, and the
  missing-DLL fallback. Details: `analysis/vk-bridge.md`.

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · implemented and built the native x64 Vulkan bridge DLL, wired delegation with fallback, self-tested all handlers and documented both run modes
