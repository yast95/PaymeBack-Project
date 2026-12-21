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

## 2026-12-21 — fifth pass: swapchain, GPU memory mirrors and fault-info stub (29-handler DLL)

- Rebuilt `runtime/vk_bridge/vk_bridge.dll` from `runtime/vk_bridge/vk_bridge.cpp` with MSVC
  14.51 x64 (`runtime\vk_bridge\build.bat`): 29 handlers, zero warnings, 402,944 bytes.
- New handler set behind `--enable-vk-bridge` only: `vkGetPhysicalDeviceFormatProperties`
  (12-byte `VkFormatProperties`), `vkGetPhysicalDeviceMemoryProperties` (520 bytes),
  `vkCreateSwapchainKHR` / `vkGetSwapchainImagesKHR` / `vkDestroySwapchainKHR` (Win32 surface,
  tracked handles, `VK_INCOMPLETE` on short buffers), `vkAllocateMemory` / `vkFreeMemory`,
  `vkMapMemory` / `vkUnmapMemory` / `vkFlushMappedMemoryRanges` /
  `vkInvalidateMappedMemoryRanges`, and a clean `vkGetDeviceFaultInfoEXT` stub. `vkMapMemory`
  never returns a host pointer: Python registers a guest allocator callback (`Runtime.alloc`),
  the DLL maps the whole allocation internally and serves a guest-heap mirror, syncing
  guest -> host on unmap/flush/free and host -> guest on map/invalidate, with a reusable mirror
  pool. `vkb_shutdown` now destroys tracked swapchains and unmaps/frees tracked allocations
  before destroying devices and logs the new counters. Unknown-call logging keeps the first 20
  calls per unknown function unthrottled; error codes use the Vulkan header values
  (`INITIALIZATION_FAILED=-3`).
- Native self-test (`.tmp/vk_native_selftest.py`, synthetic sparse guest memory) passed all 29
  handlers, including format/memory properties, swapchain create/query/short-buffer/destroy,
  allocate/map/flush/unmap/remap (`VK_WHOLE_SIZE`)/free mirror round-trip, fault-info stub,
  unknown fallbacks and the missing-DLL fallback.
- Flag-off run: exit 0, 253 lines, no `[VKBRIDGE]`, `vkCreateInstance` still returns
  `VK_ERROR_INCOMPATIBLE_DRIVER (-9)`; 249 non-summary lines identical to the baseline after
  timing normalisation (84 import symbols / 288 calls).
- Flag-on run (`analysis/vk_bridge_run.log`): exit 0, 290 lines, 20 `vk*` calls over 11
  functions, 0 unimplemented. `vkGetPhysicalDeviceFormatProperties` returned real host masks
  for `0x7a` (`0x1dd03` / `0x1dd83` / `0x58`), `0x26` (`0x1dd03` / `0x1dd83` / `0x20000058`),
  `0x41` (`0x0` / `0x0` / `0x40`) and `0x40` (`0x1dd03` / `0x1dd83` / `0x20000058`). The
  engine then entered its own validation failure path (`ANDROID_ShowUnsupportedDevice(I)V` +
  `sleep(1)` loop) without calling the swapchain or memory handlers (`memory-properties
  queries=0; swapchains created=0; memory allocations created=0; mappings=0; flushes=0;
  fault-info calls=0`). First wall reached: the engine's own device/format validation around
  `0x4016fe64`..`0x4016fe98` -> `0x401131b0`; next step is to isolate which device/format
  answer it rejects before the swapchain/memory path becomes reachable.
- Details: `analysis/vk-bridge.md`, `analysis/native-runtime.md`.

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · implemented the swapchain and guest-mirror GPU memory handlers, rebuilt and self-tested the 29-handler DLL, and recorded both run modes


## 2026-12-21 - fifth pass: full Vulkan bridge, free-list heap, window/hold, input injection

- Native Vulkan bridge (`runtime/vk_bridge/vk_bridge.cpp`) extended from 29 to 98 handlers covering
  all 93 imported `vk*` symbols (100%, `tools/vk_coverage.py --check` passes): buffers, images,
  views, samplers, shader modules, render passes, framebuffers, pipeline layouts, descriptor
  layouts/pools/sets/updates, graphics and compute pipelines (guest `VkPipelineShaderStageCreateInfo`
  fix-up), command pools/buffers, all `vkCmd*` recording calls the engine imports, fences, semaphores,
  queries. ASTC guest images/views are substituted with RGBA8 host images and decoded on the CPU with
  the vendored `astc_dec` decoder (Apache-2.0, `runtime/vk_bridge/astc/`).
- Runtime: guest heap replaced by a 512 MB best-fit free-list allocator (coalescing, splitting,
  live/peak counters); memory layout reworked (4 MB TLS, heap at `0x50000000`, 512 MB shared stack
  region at `0x70000000`); scheduler hardened (recursive mutex counts, rwlock/spinlock ownership and
  waiters, real barriers, cond-wait re-acquisition, cooperative time-slicing at import-stub
  boundaries every 512th import call); `sincos`, `remove`, `APerformanceHint_*` no-ops, LCG
  `rand`/`srand`; `PB_WATCH_ADDR`/`PB_WATCH_LEN` write watch; `__assert2` diagnostics fixed.
- Bridge window: `vkb_show_window`, `vkb_pump_messages`, `vkb_poll_input`, `vkb_client_size` exports;
  WndProc queues mouse/keyboard events; runtime `--show-window`, `--hold SECONDS` (`0` = until the
  window closes), `--autotouch`, `--surface-size WxH`; surface reported to `onSurfaceChanged` at the
  window client size (1264x681). New `play_native.cmd` one-command launcher.
- Input injection: `Runtime.send_touch()` / `send_key()` emulate Java `GameActivity.onTouchEventNative`
  / `onKeyDownNative` / `onKeyUpNative` (stack args and `s0`/`s1` floats); the JNI shim answers
  `Call*MethodV`/`Call*MethodA` on fake `MotionEvent`/`KeyEvent` objects (stable method IDs, AAPCS64
  `va_list` and `jvalue` parsing, coordinate/axis/pointer/time/history getters). Window left mouse
  button = touch down/drag/up, right button = Android BACK, keyboard mapped to Android key codes.
- Flag-on run (`analysis/native_runtime.log`, `--call all --timeout 900 --enable-vk-bridge
  --show-window --hold 75 --autotouch`): exit 0, no `[STOP]`/`[FAULT]`/`[UCERR]`/`[UNIMPL]`.
  10,878 `vk*` calls over 74 distinct functions, 0 unknown; 938 graphics + 34 compute pipelines;
  2,384 descriptor-set allocations; 2 swapchains (second at 1264x681, 6 images); 2 presents;
  ASTC 45 images / 54 copies / 3,675,072 blocks / 0 failures; 309 memory allocations, 11 mappings,
  47 flushes. Hold: 15-16 runnable threads, heap live 382.3 MB (peak 390.7 MB, 2,246 blocks, 70 free),
  194 import symbols / 8,297,366 calls / 0 on the unimplemented fallback. Input: 11 synthetic taps =
  22 `onTouchEventNative` calls, engine's `GameActivityMotionEvent_fromJava` read pointer id, tool
  type, raw X/Y and axis X/Y through the JNI shim and the native call returned 1 (handled).
- Earlier 90 s hold without input: clean as well (10,948 `vk*` calls, 74 functions, 14-15 runnable
  threads, heap live 374 MB / peak 391 MB).
- Still open: no `vkCmdDraw*` recorded by the engine yet during the hold (world-asset streaming);
  OpenSLES audio unsupported; most Java gameplay services return neutral values; multi-touch, text
  input and gamepad not wired; long-session stability and the earlier stale-`VkDevice` assert after
  swapchain recreation are not proven fixed. Emulator path (`play_on_pc.cmd`) still needs the
  Administrator hypervisor step for a full play session.
- Docs refreshed: `README.md`, `PLAY_ON_PC.md`, `CHANGELOG.md`, `analysis/native-runtime.md`,
  `analysis/vk-bridge.md`, `analysis/playability.md`.

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · completed the Vulkan bridge coverage, heap and scheduler fixes, window/hold modes and input injection, and recorded the run evidence

### Follow-up: 240 s hold reaches the engine's render loop

- `play_native.cmd --hold 240 --autotouch` (launcher smoke-tested): exit 0, no
  `[STOP]`/`[FAULT]`/`[UCERR]`/`[UNIMPL]`; 13,122 `vk*` calls over 84 distinct functions, 0 unknown;
  9 render passes / 9 presents with 7 `vkCmdDrawIndexed` + 34 `vkCmdDraw` (rendering starts at
  t≈150 s once asset streaming winds down), ~0.1 fps; 938 graphics + 34 compute pipelines, 2,393
  descriptor-set allocations, 208 compute dispatches; ASTC 49 images / 74 copies / 4,578,016 blocks /
  0 failures; 316 memory allocations, 12 mappings, 86 flushes; heap live 386.7 MB, peak 399.9 MB,
  13,521 allocs / 11,408 frees; 209 import symbols / 9,309,505 calls / 0 on the fallback; 40 synthetic
  taps = 80 `onTouchEventNative` calls handled; hold finished after 240.3 s.
- Earlier 75 s hold with 11 taps: 10,878 `vk*` calls / 74 functions, 2 presents, 22 touch calls.
- Code tweaks after the first input run: drag-move events are coalesced to the latest position per
  tick (at most 8 input events processed per tick) and the old 400-event session cap was lifted.
- `runtime/vk_bridge/build.bat` now requires an initialised MSVC environment (`INCLUDE` defined) before
  taking `cl` from PATH; otherwise it falls through to vswhere/vcvars64.
