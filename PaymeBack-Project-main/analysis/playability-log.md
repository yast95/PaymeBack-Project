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

## 2026-12-22 - sixth pass: native aarch64 import stubs, frame capture, black-frame diagnosis

- `runtime/arm64_stubs.py`: hand-assembled aarch64 implementations of the hottest imported
  libc/libm entry points, mapped outside the hooked thunk page (`NATIVE_BASE=0x11000000`) and bound
  directly by `load_elf.resolve`/`dlsym` so they execute in Unicorn's TCG engine with no Python
  round-trip. `expf` and `sincosf` (libm hot spots: ~8 M `expf` calls per session) are bound by
  default, cutting start-up (`onSurfaceChangedNative`) from ~133 s to ~75 s. Opt-in libc stubs
  (`memcpy`/`memmove`/`memset`/`memcmp`/`strncmp`/`strlen`/`strcmp`, with a large-size slow path
  that returns to the Python thunk) are selectable via `PB_NATIVE_STUBS=all|...` and
  `PB_NO_NATIVE_STUBS=1|...`; binding all of them regressed asset streaming ~4x because the streamer
  threads starved the cooperative yield tick (every 512th Python import call) that lets the
  deferred-upload submitter run. `tools/native_stubs_selftest.py` validates all stubs in CI
  (`NATIVE_STUBS_QUICK=1`) and `scripts/verify.ps1`.
- Frame capture for evidence: `--capture-dir DIR` / `PB_CAPTURE_DIR` makes the bridge read back the
  presented swapchain image before `vkQueuePresentKHR` and write a 24-bit BMP (`vk_0001.bmp`, ...).
  The capture barrier sets `srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT` so render-pass colour
  writes are flushed before `CmdCopyImageToBuffer`.
- Diagnostic instrumentation in the bridge: image-view / render-pass / framebuffer records,
  `PB_VK_LOG_ALL=1` (unthrottled call log), `PB_DEBUG_CLEAR` (forced opaque red clear), and
  `PB_DEBUG_FRAG` (constant-red fragment shader) to separate capture, vertex/draw and fragment
  paths. Capture lines report `renderPassesTargetingImage`, `lastFramebuffer`, `nonzeroPixels`,
  `maxChannel`, `sumRgb`.
- Findings from runs 36-41 (210-215 s holds, exit 0, 0 faults, 0 unimplemented imports):
  the engine's render loop runs (9 presents / 8 captured frames, 17 draws, 5 draw calls per frame,
  138 `bindPoint=0` graphics pipeline binds, 938 graphics + 34 compute pipelines all `VK_SUCCESS`);
  render passes target the captured swapchain image (`renderPassesTargetingImage=1..6`, colour
  attachment `loadOp=CLEAR` black, `storeOp=STORE`), yet every captured frame has
  `nonzeroPixels=0/860784`. With `PB_DEBUG_CLEAR=1`, frame 1 is fully red
  (`860784/860784`, `maxChannel=255`), proving the render-pass/capture readback path works.
  The barrier fix alone did not make the game's own frames non-black, so the black output comes
  from the game's fragment stage/textures, not from the capture path. Deferred ASTC copies
  (41 in run37, source from a device-local compute-output buffer) read back non-ASTC block bytes
  (`00180000...`), causing 5,102 rejected blocks out of 4.58 M decoded; those uploads are skipped.
- Regressions re-run: `verify.ps1` (4/4, 3/3 CTest passed), `vk_coverage.py --check` (93/93),
  `native_stubs_selftest.py` (quick, passed), `vk_native_selftest.py`, `input_selftest.py`,
  `vk_deferred_selftest.py` (all passed).

### Follow-up: visible frames via viewport scaling (run44, 46, 47)

- Root cause of the all-black captured frames found: the engine sets a fixed **2400x1080** dynamic
  viewport/scissor regardless of surface size, so with the default 1264x681 swapchain its UI was
  cropped off-screen. With `PB_WINDOW_W=2400 PB_WINDOW_H=1080` (window clamped by the 1920x1080
  desktop to 1924x1061) run44 showed the first non-black pixels (`maxChannel=9 -> 35 -> 56`, a
  right-edge orange gradient strip). With `PB_SURFACE_W=2400 PB_SURFACE_H=1080` (forcing the
  reported surface/surface-capability/swapchain extent to 2400x1080) run46 rendered the full
  2400x1080 design-resolution image: an orange gradient bar at (1899..1950, 452..627) plus a small
  spinner near the top-right corner, brightness rising over frames (`maxChannel=59 -> 112 -> 148`).
- Fix: the bridge now scales any dynamic viewport/scissor larger than the swapchain down uniformly
  (letterboxed) in `h_vk_cmd_set_viewport`/`h_vk_cmd_set_scissor`, recording the scaled values in
  `state_ops` so continuation segments after deferred-ASTC splits replay the same state. Opt out with
  `PB_NO_VIEWPORT_SCALE=1`.
- Run47 (default 1264x681 window, 215 s hold, `--capture-dir`, exit 0, 0 faults, 0 unimplemented
  imports): 12,543 `vk*` calls / 84 functions, 938 graphics + 34 compute pipelines, 9 presents /
  7 captured frames; frames 4-7 now show non-black game content (`3081 -> 3175 -> 3210 -> 3210`
  nonzero pixels, `maxChannel=59 -> 112 -> 148 -> 170`), with the orange gradient bar and spinner
  fully inside the window. ASTC 49 images / 110 copies / 4,583,090 blocks / 5,062 decode failures
  (all from the 41 deferred compute-output copies, skipped); heap peak 396.7 MB. The game is still on
  its loading screen (~0.1 fps under emulation): full play needs streaming to finish and Java
  gameplay services that currently return neutral values.

## 2026-12-22 - seventh pass: cooperative yield gate for native libc stubs

- Profiled a short native run (`cProfile`, `.tmp/profile.out`, 91 s): ~81% of wall time is Unicorn TCG
  executing guest ARM64 instructions, ~18% is Python import hooks (202,901 `_h_import` calls,
  ~73 us each); 74% of import calls are `memset`/`memcpy`/`strncmp`. The native libc stubs were
  disabled by default only because bypassing the Python import hook stopped the cooperative yield
  tick (every 512th import call) and starved the asset-streamer threads (~4x slower, run32/run35).
- Added a cooperative **yield gate** to all seven libc stubs in `runtime/arm64_stubs.py`: a shared
  32-bit counter at `YIELD_COUNTER_ADDR` (`0x11004000`) is decremented per call; every 512th call
  tail-branches (`br x16`, LR untouched) to a dedicated per-stub thunk whose handler
  (`Runtime.yield_at`) saves the thread PC at the stub body and resumes with all registers intact
  (no x0 clobber). Large copies still tail-call the host Python thunk via the slow-path slot.
  All nine stubs are now enabled by default. `tools/native_stubs_selftest.py` covers the counter
  reload, x0 survival and memcpy correctness across a yield.
- A/B on the same PC (215 s hold, `--capture-dir`, default 1264x681 window, exit 0, 0 faults,
  0 unimplemented imports, 0 vk upload failures): run47 (libm-only default) vs runAB (gated libc
  default) — `initializeNativeCode` start-up **79.4 s -> 43.3 s** (~1.8x), Python import-hook calls
  **962,569 -> 98,486** (~10x), same visible loading-screen progression (`maxChannel=59 -> 112 ->
  148`), 12,335 `vk*` calls / 6 captured frames vs 12,543 / 7, ASTC 4,577,522 blocks decoded with
  4,958 decode failures (blank sentinels), heap peak 388.6 MB. No scheduler starvation.

## 2026-12-23 - eighth pass: 2 GB heap, powf/sinf/cosf stubs, long-hold evidence, fuzz battery

- Long hold (900 s) with the yield-gated default stubs died at ~440 s with
  `[HEAP] heap exhausted: need 157270944 bytes (align 16), bump used 444 MB`: the engine requests a
  150 MiB block after streaming the world packs. Raised `HEAP_SIZE` from 512 MB to 2 GB
  (`0x8000_0000`), moved the shared stack to `0xD000_0000` and the exit sentinel to `0xF000_0000`.
- RunBig (900 s hold, 2 GB heap, default 1264x681 window, exit 0): **full 900.0 s**, 0 faults,
  0 unimplemented imports, 2,510,619 import calls (top: `powf` x1,663,790, `sinf` x571,760,
  `free` x43,196, `realloc` x37,380), 34,818 `vk*` calls / 84 functions, 239 `vkQueuePresentKHR` /
  60 captured frames (cap 60), 1,184 `vkCmdDraw` + 237 `vkCmdDrawIndexed`, 269 deferred ASTC
  uploads completed (0 skipped, 0 upload failures), heap 607.1 MB peak / 451 MB live, 0 errors.
  Captured frames 4-60 show the loading progress bar and spinner with steadily rising coverage
  (`nonzeroPixels` 3080 -> 4682, `maxChannel` 187, `sumRgb` 26,348 -> 663,208): the engine is still
  loading at ~0.08 fps.
- Native stubs: added `sinf` and `cosf` (share the `sincosf` body via PC-relative `bl` with a
  16-byte aligned frame), and `powf` (double-precision `2^(y*log2(x))`, degree-16 log2 Taylor
  polynomial, degree-9 exp2 polynomial, C99 special cases, odd/even sign for negative integer
  bases). Fixed `sincosf(±inf)` to return NaN on both components. All twelve stubs are default-on.
  RunPow (240 s hold) confirms `powf`/`sinf`/`cosf`/`expf`/`sincosf` no longer appear in Python
  import counts; 0 faults. A real mouse click/drag on the window during that run produced 11
  `onTouchEventNative` calls (down/move/up) delivered end-to-end.
- New test tooling: `tools/stub_fuzz.py` (differential fuzz of all stubs against Python semantics,
  callee-saved register checks, slow-path boundary, overlapping memmove, randomized yield-counter
  sequences; 2,796 checks pass) and `tools/astc_fuzz.cpp` (300,000 structured/random ASTC blocks
  across all block dimensions/sRGB modes: 0 crashes, 0 overruns, blank sentinel always rejected).
  `scripts/verify.ps1` is now 5 steps (stub fuzz added) and CI runs the stub fuzz too.
  `verify.ps1` 5/5 passed, CTest 3/3, `vk_coverage.py --check` 93/93, `vk_native_selftest.py`,
  `input_selftest.py`, `vk_deferred_selftest.py` all pass.
- Edge-mode validation on the final build (all exit 0, 0 faults / 0 unimplemented imports):
  `PB_NO_NATIVE_STUBS=1` falls back to the Python hook path cleanly (8,154,401 import calls in a
  4 s hold); `--autotouch --hold 12` injects synthetic taps; `PB_DEBUG_CLEAR=1 --capture-dir`
  produces fully red captured frames (860,784/860,784 pixels, `maxChannel=255`), confirming the
  capture readback path end-to-end.

## 2026-12-23 - ninth pass: AEHD package staged, TCG fallback tested, acceleration still needs an Administrator

- Account check: `IsInRole(Administrator) = False`; `whoami /groups` shows mandatory integrity
  S-1-16-8192 (medium) and no Administrators group; `Get-WindowsOptionalFeature -Online` fails
  with "requires elevation"; `Win32_SystemDriver` has no `aehd`/`gvm` entry and
  `System32\drivers\aehd.sys` / `gvm.sys` do not exist; `HypervisorPresent = False`;
  `emulator -accel-check` -> `accel: 11 - Unable to open AEHD device: ERROR_ACCESS_DENIED`.
  Both AEHD install and DISM need an Administrator token, so the driver cannot be installed
  from this session.
- Staged the driver: downloaded `https://dl.google.com/android/repository/aehd-windows_v2.2.zip`
  (175,928 bytes, 200) and extracted it to
  `%LOCALAPPDATA%\Android\Sdk\extras\google\Android_Emulator_Hypervisor_Driver\`
  (`aehd.Inf`, `aehd.Sys`, `aehd.cat`, `README.txt`, `silent_install.bat`,
  `silent_install_safe.bat`). `scripts/enable_emulator_accel.cmd` now downloads the zip itself if
  the folder is empty before running `silent_install.bat`, then falls back to DISM.
- TCG fallback (`-accel off`, emulator 37.2.13) matrix, 15-30 s timeouts: `-gpu host` rc=139
  (segfault), default GPU rc=139, `-gpu swiftshader_indirect -cores 6` rc=139,
  `-gpu swiftshader_indirect -memory 2048 -cores 4` rc=139, `-gpu swiftshader_indirect` and
  `-gpu swiftshader_indirect -memory 4096` survive (timeout rc=124). So SwiftShader works and any
  explicit `-cores` crashes qemu.
- Boot attempt with `-accel off -gpu swiftshader_indirect -memory 4096 -no-boot-anim`:
  `adb devices` shows `emulator-5554 offline` within 3 s and stays offline; after 160 s the qemu
  process has used only 0.7 s of CPU (delta 0.00 s over 1.5 s). `-show-kernel` prints no kernel
  line, and adding `-qemu -accel tcg` gives the same idle process. The vCPU never runs: the x86_64
  AVD does not boot under TCG on this emulator build. `-cores` is therefore skipped and
  `-gpu swiftshader_indirect` forced in the new `play_on_pc.ps1 -AccelOff` switch (diagnostic
  mode only, default boot timeout 1800 s).
- Docs updated: `PLAY_ON_PC.md`, `analysis/playability.md`, `CHANGELOG.md`.

## 2026-12-23 - tenth pass: AEHD active, emulator boots, PairIP license gate blocks sideloaded launch

- The user ran `silent_install.bat` elevated. `emulator -accel-check` -> `accel: 0 - AEHD (version 2.2)
  is installed and usable`; `Win32_SystemDriver` shows `aehd` Running/System (`DRIVERS\aehd.sys`).
- Accelerated boot (emulator 37.2.13, `-gpu host -memory 4096 -no-boot-anim -no-snapshot-load`):
  `Boot completed in 57518 ms` (57.5 s), `emulator-5554 device`, host GPU
  `NVIDIA GeForce GTX 1650` Vulkan 1.4.357, `native.bridge=libndk_translation.so`,
  `abilist=x86_64,arm64-v8a`. First launcher attempt failed on `Start-Process` ("Key already added
  HTTPS_PROXY/https_proxy"); added a `Process.Start` fallback and cleared stale AVD lock files left by
  the earlier TCG crash tests.
- `play_on_pc.ps1 -NoStart`: `Installing 20 APK splits (base + config)... Success`;
  `am start` created the process (`Start proc ... net.apex_designs.pb3`), splash screen, landscape
  2400x1080, nativeloader loaded `split_config.arm64_v8a.apk`.
- The game then exits ~2 s after start: `I/LicenseClient: Local install check failed due to wrong
  initiating package.` -> `Connecting to the main licensing service...` -> `W/Finsky: net.apex_designs.pb3:
  No account found.` -> `I/pex_designs.pb3: System.exit called, status: 0`. `PaybackActivity` is wrapped
  by Google Play PairIP (`com.pairip.licensecheck.LicenseActivity`): sideloaded installs without a
  signed-in Play account that owns the title are rejected. Screenshot of the emulator shows the Google
  Play "Sign in" screen. Bypassing PairIP is DRM circumvention and is not attempted.
- `play_on_pc.ps1` now checks `pidof net.apex_designs.pb3` 3 s after launch and prints the PairIP
  diagnosis (validated by re-running `-NoStart`: install Success, diagnosis printed with the
  LicenseClient lines).
- Next step for emulator play: sign in to Google Play in the emulator window with an account that owns
  the title and install from Play. Native runtime (`play_native.cmd`) is unaffected by the Java license
  activity.
