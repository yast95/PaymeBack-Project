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
