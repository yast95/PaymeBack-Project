# Native user-mode aarch64 runtime — what runs, how far it gets

Date: 2026-12-21
Scope: local package `extracted/arm64/lib/arm64-v8a/libpayback3.so` (aarch64, 6,133,608 B) driven directly
on this Windows x86_64 PC with no emulator and no VM.
Tooling: `runtime/a64runtime.py` on Python 3.11+ (tested on 3.13 and 3.14) with Unicorn Engine 2.1.4 and
Capstone 5.0.7 (see `requirements.txt`).
Canonical run log: `analysis/native_runtime.log` (overwritten by every run).

## Short answer

The prototype executes the title's real aarch64 engine code in user mode on the PC CPU: ELF load and
relocation, `.init_array`, `JNI_OnLoad` (24 GameActivity natives), `initializeNativeCode`, the full
GameActivity lifecycle, the engine's own start-up and — through the opt-in native Vulkan bridge
(`runtime/vk_bridge/vk_bridge.dll`) — its complete graphics initialisation on the host GPU: host
`VkInstance`/`VkDevice`, a real Win32 window, **938 graphics pipelines, 34 compute pipelines, 2,393
descriptor-set allocations, ASTC texture decoding (49 images / 74 copies / 4.58 M blocks in the latest
run, 0 failures), swapchain creation, and real rendered frames** — the engine records
`vkCmdBeginRenderPass` + `vkCmdBindPipeline` + `vkCmdBindVertexBuffers`/`vkCmdBindIndexBuffer` +
`vkCmdDraw`/`vkCmdDrawIndexed` and presents to the window.

With `--show-window --hold` the bridge window stays visible and the guest threads keep running
indefinitely: a 240 s hold completes cleanly (exit 0, no fault, no `[STOP]`, 0 unimplemented imports).
The engine spends roughly the first 150 s of the hold streaming/decoding world assets, then enters its
render loop: in the latest run 9 render passes / 9 presents were recorded between t≈150 s and t≈235 s
(7 `vkCmdDrawIndexed` + 34 `vkCmdDraw` calls, including a 2,304-index mesh and full-screen quads),
about one frame every 10–20 s of wall-clock time under Unicorn emulation. Window mouse/keyboard input is
translated into Android touch/key events (`onTouchEventNative`, `onKeyDownNative`, `onKeyUpNative` with a
fake `MotionEvent`/`KeyEvent` Java object model), and `--autotouch` injects a synthetic tap every 5 s to
exercise that path without a human at the window: in the latest run 40 taps (80 `onTouchEventNative`
calls) were delivered end-to-end — the engine's `GameActivityMotionEvent_fromJava` queried
`getPointerId`, `getToolType`, `getRawX`, `getRawY`, `getAxisValue(X)`, `getAxisValue(Y)` through the
JNI shim, got the injected coordinates back, and `onTouchEventNative` returned `1` (handled).

What it is **not yet**: a complete, playable game session at usable speed. Rendering advances at a
fraction of a frame per second under instruction-level emulation; audio is still degraded (OpenSLES
returns `SL_RESULT_CONTENT_UNSUPPORTED`), and most Java-side gameplay services (cloud save, Play Games,
billing, ads, share) are neutral 0-returning callbacks. For a full play session on this PC the
emulator route (`play_on_pc.cmd`, see `PLAY_ON_PC.md`) remains the reference path; the native runtime
is now a working prototype that renders the engine's own frames in a real window and accepts input.

## How to run

One command (launcher):

```
play_native.cmd                  window visible, runs until you close it or press Ctrl+C
play_native.cmd --hold 60        run 60 seconds then exit
play_native.cmd --autotouch      also inject a synthetic tap every 5 seconds
```

Directly:

```
cd <project-root>
python runtime\a64runtime.py --call all --timeout 900 --enable-vk-bridge --show-window --hold 0
```

Options: `--call init_array|JNI_OnLoad|initializeNativeCode|all`, `--only N` (single `.init_array` entry),
`--no-lifecycle` (stop after `initializeNativeCode`), `--timeout S`, `--trace`,
`--enable-vk-bridge` (route `vk*` to the native DLL), `--show-window` (show the bridge window),
`--hold S` (`0`/negative = until the window is closed or Ctrl+C; the hold loop pumps Win32 messages
and injects input), `--autotouch` (synthetic tap every 5 s during the hold), `--surface-size WxH`
(override the surface size reported to `onSurfaceChanged`; default is the bridge window client size,
e.g. `1264x681`, or `2400x1080` without a bridge window), `--capture-dir DIR` (save every frame the
engine presents as `DIR/vk_0001.bmp`, `vk_0002.bmp`, ... read back from the Vulkan swapchain by the
bridge; at most `PB_CAPTURE_MAX` frames, default 60).

Notes:
- `python` in a PowerShell prompt on this PC resolves to a 0-byte Windows Store stub; use `py -3`,
  the launcher `play_native.cmd`, or an explicit interpreter path (e.g. `scripts\verify.ps1 -Python <path>`).
- The run needs the local `extracted/` copy, `tools/pylib` (Unicorn/Capstone) and
  `runtime/vk_bridge/vk_bridge.dll` (built by `runtime/vk_bridge/build.bat`).
- Start-up takes ~43 s with the default yield-gated native stubs (it was ~75 s with the libm-only
  set and ~135 s before native stubs); the engine then presents two clear frames, and a hold needs
  roughly 150 s more of asset streaming before the engine enters its draw/present loop and drawn
  frames appear in the window. A 900 s hold completes with 239 presents, 60 captured frames,
  1,184 `vkCmdDraw`, 237 `vkCmdDrawIndexed`, 2,510,619 import calls and 607 MB peak heap.
- Run outputs go to `analysis/native_runtime.log`; the run creates only `.runtime-data/files` and
  `.runtime-data/obb` inside the project (ignored by git). Disassembly helper:
  `python runtime\disasm.py <runtime_va_hex> [count] [before]`.

## What the prototype implements

- **ELF loader**: manual ELF64 parse of `libpayback3.so`, maps every `PT_LOAD` at `0x40000000` (including
  the ~78 MB BSS segment), applies 2,948 `RELA` relocations (`RELATIVE`, `GLOB_DAT`, `JUMP_SLOT`, `ABS64`,
  `IRELATIVE`) and the 4,548 entries of the Android packed relative table (`DT_ANDROID_RELR`).
- **Memory layout**: stub thunks at `0x10000000`, TLS at `0x20000000` (16 KB/thread), fake JavaVM/JNIEnv
  tables at `0x30000000`, image at `0x40000000`, **2 GB guest heap at `0x50000000`** with a best-fit
  free-list allocator (coalescing, splitting at ≥64 B remainder; `free`, `realloc`, `munmap` return
  blocks; live/peak counters in the summary), shared stack region at `0xD0000000` (2 MB/thread), exit
  sentinel at `0xF0000000`. The heap was raised from 512 MB after a 900 s hold died at ~440 s with
  `heap exhausted: need 157270944 bytes`; with 2 GB the same hold peaks at 607 MB and completes.
- **Import thunks**: 354 undefined symbols bound to 16-byte `ret` thunks, dispatched to Python handlers
  (bionic libc/libm/libdl/liblog, JNIInvokeInterface and JNIEnv tables, `AAsset*`, `ALooper*`,
  `ANativeWindow*`, `AConfiguration*`, OpenSLES, Vulkan, zlib, pthread, stdio, `APerformanceHint_*`
  no-ops). Every unhandled import logs `[UNIMPL] <name>` and returns 0; the latest full run reports
  **0 imports on that fallback path**.
- **Native aarch64 stubs** (`runtime/arm64_stubs.py`): hand-assembled aarch64 routines mapped at
  `0x11000000` (outside the hooked thunk page) that `load_elf` and `dlsym` bind directly, so those calls
  run in Unicorn's TCG engine with no Python hook. All twelve are enabled by default: `expf`, `sincosf`,
  `sinf`, `cosf`, `powf`, `memcpy`, `memmove`, `memset`, `memcmp`, `strncmp`, `strlen`, `strcmp`.
  `sinf`/`cosf` call the `sincosf` body with a PC-relative `bl` and a 16-byte aligned frame; `powf`
  evaluates `2^(y*log2(x))` in double precision (degree-16 log2 Taylor polynomial, degree-9 exp2
  polynomial, C99 special cases, odd/even sign for negative integer exponents). `sincosf` returns NaN
  for ±inf on both components. The libc routines were earlier
  left opt-in because bypassing the Python import hook stopped the scheduler's cooperative yield tick
  and starved the asset-streamer threads (~4x slower, run32/run35 vs run34). They now carry a periodic
  **yield gate**: a shared 32-bit counter at `YIELD_COUNTER_ADDR` (`0x11004000`) is decremented on each
  call, and every 512th call tail-branches (`br x16`, leaving LR untouched) to a dedicated per-stub
  thunk whose handler (`Runtime.yield_at`) saves the thread PC at the stub body and resumes with all
  registers intact — no x0 clobber. Large copies (size ≥ 2 KB / 1 KB) still tail-call the host Python
  thunk via a literal-pool slow-path slot. Measured A/B on the same PC (215 s hold, run47 vs runAB):
  `initializeNativeCode` start-up 79.4 s → 43.3 s, import-hook calls 962,569 → 98,486 (~10x fewer);
  in the 900 s run the engine's 1,663,790 `powf` and 571,760 `sinf` calls run as native stubs,
  same visible loading-screen frames, 0 faults / 0 unimplemented imports. `PB_NATIVE_STUBS=all|name1,name2`
  and `PB_NO_NATIVE_STUBS=1` select stubs; `tools/native_stubs_selftest.py` checks the semantics,
  callee-saved registers, slow path, yield gate and relocation targets.
- **Frame capture**: `--capture-dir DIR` sets `PB_CAPTURE_DIR`; the bridge copies each presented
  swapchain image to a readback staging buffer before `vkQueuePresentKHR` and writes `vk_NNNN.bmp`
  (the engine's real Vulkan output, independent of other windows on the desktop). Bridge diagnostics
  `PB_VK_LOG_ALL=1`, `PB_DEBUG_CLEAR` (forced red clear), `PB_DEBUG_BLEND` (opaque pipelines) and
  per-frame pixel stats help separate capture, vertex/draw and fragment/texture issues: with
  `PB_DEBUG_CLEAR=1` frame 1 is fully red (`860784/860784`). The bridge scales the engine's fixed
  2400x1080 viewport/scissor to the window (default on), so captured frames show the engine's own
  loading screen (orange gradient bar + spinner); `PB_WINDOW_W`/`PB_WINDOW_H` and
  `PB_SURFACE_W`/`PB_SURFACE_H` override window/surface size (see `analysis/vk-bridge.md`).
- **Fake Java VM / JNIEnv**: 233-slot JNIEnv table plus an 8-slot JavaVM table; class/method/field tokens
  (method IDs are stable per class+name+signature), fake strings, `RegisterNatives` recording (the 21
  `PaybackActivity` natives plus 24 GameActivity natives), and a minimal **Java object model** for
  `android.view.MotionEvent` / `KeyEvent`: `Call*MethodV` parses the AAPCS64 `va_list` (and `Call*MethodA`
  the `jvalue` array) and answers `getAction`, `getActionMasked`, `getActionIndex`, `getPointerCount`,
  `getHistorySize`, `getPointerId`, `getToolType`, `getX`/`getY`/`getRawX`/`getRawY`, `getAxisValue`,
  `getPressure`/`getSize`/`getTouchMajor`/…, `getEventTime`/`getDownTime`, `getMetaState`, `getSource`,
  `getDeviceId`, `getFlags`, `getEdgeFlags`, `getXPrecision`/`getYPrecision`, `getHistoricalEventTime`,
  `getHistoricalX`/`getHistoricalY`/`getHistoricalAxisValue`/…, plus the `KeyEvent` getters
  (`getAction`, `getKeyCode`, `getEventTime`, …). Other `Call*Method*` callbacks still return neutral
  values (0 / 0.0f) and are logged with their resolved method name and signature.
- **Input injection**: `Runtime.send_touch(action, pointers)` / `send_key(action, key_code)` emulate the
  Java `GameActivity.onTouchEventNative(long, MotionEvent, int, int, int, int, int, long, long, int, int,
  int, int, int, int, float, float)` and `onKeyDownNative`/`onKeyUpNative(long, KeyEvent)` calls,
  including the stack arguments and the `s0`/`s1` precision floats. The guest's own
  `GameActivityMotionEvent_fromJava` reads the fake event through the JNI shim and fills the engine's
  event structure; the registered native callback at `GameActivity*+0xb8/0xc0/0xc8` is then invoked.
  During `--hold`, Win32 mouse left button = touch down/drag/up (window client coordinates scaled to the
  surface size), right button = Android BACK (keycode 4), keyboard = Android key codes (Esc→BACK,
  Enter→ENTER, Space, arrows→DPAD, letters/digits), wheel ignored.
- **Cooperative scheduler**: real pthreads (GameActivity worker, audio polling worker, asset/texture
  streaming workers — up to 15+ runnable threads). Each thread has its own stack, TLS (`TPIDR_EL0`),
  saved x0–x30/SP/NZCV/Q0–Q31. Context switches happen only at safe points: blocking calls (mutexes with
  recursion count and ownership, rwlocks, spinlocks, barriers, condition variables with timed waits,
  `pthread_join`, `pthread_once`, semaphores, `sleep`/`usleep`/`nanosleep`) and cooperative time-slicing
  at import-stub return boundaries (every 512th import call) so CPU-bound decode threads cannot starve
  the rest. Arbitrary instruction-level preemption is intentionally avoided (it corrupts Q-register
  high halves and faults inside FP/decoder code).
- **ALooper + pipes**: `pipe`/`pipe2`, `eventfd`, `fcntl`, `read`, `write`, `poll` emulated in process;
  `ALooper_prepare/forThread/addFd/removeFd/wake/pollOnce/pollAll` implement fd readiness and blocking
  with timeout, which is how GameActivity's command pipe delivers `APP_CMD_INIT_WINDOW`,
  `APP_CMD_TERM_WINDOW`, etc.
- **Assets**: `AAssetManager_open` reads `extracted/assets/<path>` (relative paths only; missing assets
  return NULL like a real device without the split), `AAsset_read/seek64`, `funopen`/`fopen`/`fread`/
  `fseek`/`ftell`/`fgets`/`fclose` are backed by those asset buffers or by real host files under the
  project. `remove`, `sincos`, `sincosf`, `rand`/`srand` (LCG) are implemented.
- **Vulkan bridge** (`--enable-vk-bridge`): `runtime/vk_bridge.py` loads the native x64 DLL
  `runtime/vk_bridge/vk_bridge.dll` and delegates every `vk*` call to `vkb_dispatch`. The DLL loads the
  host `vulkan-1.dll` dynamically and translates **98 entry points covering 93 of 93 imported `vk*`
  symbols (100.0%, `python tools/vk_coverage.py --check` passes)**: instance/physical-device/device,
  Android→Win32 surface on the bridge's own window, swapchain (create/destroy/images/acquire/present),
  memory (allocate/free/map/unmap/flush/invalidate with guest-heap mirrors so no host pointer reaches
  the guest), buffers/images/views/samplers, shader modules, render passes, framebuffers, pipeline
  layouts, descriptor set layouts/pools/sets, graphics and compute pipelines (with the guest
  `VkPipelineShaderStageCreateInfo` fix-up), command pools/buffers, all `vkCmd*` recording calls
  (including clears, copies, barriers, push constants, bind/dispatch) and query pools. Textures whose
  guest format is ASTC are substituted with RGBA8 images on the host and their blocks decoded on the
  CPU (49 images / 74 copies / 4.58 M blocks in the latest run, 0 failures). A synthetic-trampoline mechanism serves
  `vkGetDeviceProcAddr`/`vkGetInstanceProcAddr`, and unknown `vk*` calls are logged with the exact name
  and arguments before returning a neutral error. Details: `analysis/vk-bridge.md`.
- **Bridge window**: a 1280x720 Win32 window (`A64VkBridgeTestWnd`, client area 1264x681) created hidden
  at bridge init; `vkb_show_window` shows it with the title "PaymeBack aarch64 runtime",
  `vkb_pump_messages` pumps its message queue (WM_CLOSE/WM_DESTROY end the hold), `vkb_poll_input`
  drains mouse/key events and `vkb_client_size` reports the client area.
- **Debug aids**: `PB_WATCH_ADDR`/`PB_WATCH_LEN` install a memory-write watch (guest and Python-side
  writes) that logs `[WATCH]` lines with the call stack; `[UNIMPL]`/`[STOP]`/`[UCERR]`/`[FAULT]`
  diagnostics include the resolved symbol/offset and the faulting thread; every 10 s of hold the
  runtime logs `[HOLD]` counters plus a compact thread map (`name=R|B(kind)@pc`, e.g.
  `t63=R@0x4023db9c t26=B(join)@0x405a8c88`) showing which guest threads are runnable and where the
  others are blocked; `--capture-dir` saves presented frames as BMP.

## Observed execution (final `--call all --enable-vk-bridge --show-window --hold` run)

| Stage | Result |
|---|---|
| Load | `libpayback3.so` mapped at `0x40000000`; 2,948 RELA + 4,548 RELR applied; 2,756 defined symbols, 354 undefined |
| `.init_array` (10 entries) | all 10 return to their caller |
| `JNI_OnLoad(JavaVM*, NULL)` | returns `0x10006` (JNI 1.6); `FindClass('net/apex_designs/pb3/PaybackActivity')`, 21 x `RegisterNatives` |
| `initializeNativeCode(...)` | returns a non-null handle (`0x50003c70`); creates `threaded_app`, spawns `android_app_entry` (worker thread); sets up two pipes and its looper |
| `setInputConnectionNative` / `onStartNative` / `onResumeNative` | return; worker processes Start/Resume (`activityState=11` → `12`) |
| `onSurfaceCreatedNative` | worker receives `NativeWindowCreated` + `APP_CMD_INIT_WINDOW`; engine start-up begins; returns |
| `onSurfaceChangedNative` | reports surface `1264x681` (bridge window client size); engine completes start-up (see below); returns after ~130 s of emulated work |
| `onWindowFocusChangedNative` / `onWindowInsetsChangedNative` | return; worker processes `WindowFocusChanged` / `WindowInsetsChanged` |
| Hold (240 s + `--autotouch`, launcher `play_native.cmd`) | clean: no `[STOP]`, `[FAULT]`, `[UCERR]` or `[UNIMPL]`; 9–16 runnable threads; **13,122 `vk*` calls over 84 distinct functions**, 0 unknown; 938 graphics + 34 compute pipelines, 2,393 descriptor-set allocations, 208 compute dispatches; **9 render passes / 9 presents with 7 `vkCmdDrawIndexed` + 34 `vkCmdDraw`** (rendering starts at t≈150 s, about one frame per 10–20 s); 2 swapchains (second at `1264x681`, 6 images); ASTC 49 images / 74 copies / 4,578,016 blocks / 0 failures; 316 memory allocations, 12 mappings, 86 flushes; heap live 386.7 MB of 512 MB, peak 399.9 MB, 2,246 blocks, 133 free blocks, 13,521 allocs, 11,408 frees; 209 distinct import symbols, 9,309,505 calls, 0 on the unimplemented fallback; 80 `onTouchEventNative` calls (40 synthetic taps) handled; hold finished after 240.3 s |

### What the engine does during start-up

1. Reads `ANativeWindow` size and Java callbacks (`getCacheDir`, `getPackageCodePath`,
   `ANDROID_GetLargestScreen`, `ANDROID_ResetState`, `ANDROID_getScreenDensity`, `ANDROID_getScreenPPI`).
2. Opens/creates `<filesDir>/device_id` through `fopen`; opens `Data/Additional/Phrases_data.dat`
   (114,268 B) and `Phrases_main.dat` (19,358 B) through `AAssetManager_open` + `funopen`.
3. Loops over the phrase table: `ANDROID_ResetPhrases(I)V` then `ANDROID_StorePhrase(ILjava/lang/String;)V`
   about 3,900 times (each with `NewStringUTF` + local ref cleanup); tries `<filesDir>/receivedURL.dat`.
4. Audio: `slCreateEngine` returns 9 → the engine degrades (no crash) and spawns a polling worker
   (`usleep(10666)` loop).
5. Graphics: `vkCreateInstance` → Android surface on the bridge window → physical device (GTX 1650) →
   `vkCreateDevice` → format/memory queries → shader modules and **938 graphics pipelines / 34 compute
   pipelines** → descriptor pools/sets → command buffers; loads ASTC textures (decoded to RGBA8 on the
   host via the bridge's substitution path) and streams more assets (`Data/Additional/*.amct`,
   `MipHints_android.dat`, character/apparel texture groups) in worker threads; creates the swapchain,
   acquires images, records clear passes and presents.
6. Render loop (reached ~150 s into a hold): the asset workers wind down (runnable threads drop from
   ~15 to ~9), then the engine repeatedly acquires a swapchain image, begins a render pass, binds
   pipeline/descriptor sets/vertex and index buffers, issues `vkCmdDrawIndexed` (2,304 indices) and a
   handful of full-screen `vkCmdDraw` calls (6 or 8,010 vertices), ends the pass and presents. In the
   240 s hold 9 frames were presented (≈0.1 fps under Unicorn emulation).

## Limits and what is still missing

- **Speed**: once the engine's one-time lookup-table init (`t20`, ~685 s in emulation) and world
  generation (`t27`) finish, the render loop sustains **≈7.2 fps** (8,046 `vkQueuePresentKHR` over
  ~1,115 s of active rendering in the 1,800 s definitive hold, `.tmp/definitive.log`) with 40
  captured frames showing the title's animated logo/spinner. The earlier ≈0.08–0.1 fps figure was
  measured on the loading screen before the world was built; the startup sync hooks
  (`PB_WAIT_INIT=1`, `PB_WAIT_WORLD=1`, on by default) are what let the engine reach its render loop
  without the `ROAD_CheckWorldSignature` assert. Startup to active rendering is ~12 min, dominated
  by the pure-compute init jobs (~900 float-table jobs in TCG) and asset streaming; both startup and
  the ~7 fps ceiling are TCG-bound. A 45 s hold profile (`.tmp/profile_hold.out`) attributes 88% of
  wall time to `uc.emu_start` (TCG guest execution) and ~10% to Python import hooks / Vulkan bridge,
  so removing all Python overhead would gain at most ~1.1x. The locally patched LTCG Unicorn DLL
  (`tools/unicorn_local/unicorn.dll`, selected by default, ~7% faster) and V128 TCG disabled on
  Windows (`choose_vector_type=0`, scalar path because Windows TCG vector temps segfault) bound the
  achievable throughput. A Unicorn microbenchmark (20 M-iteration ARM64 loop) shows the restricted
  `UC_HOOK_CODE` on `STUB_BASE` adds no overhead to other code (0.06 s with or without the
  unrelated-range hook; a global hook would be ~600x slower). Reaching 10-30 fps is not possible
  with this execution engine; the Android emulator with hardware acceleration
  (`scripts/enable_emulator_accel.cmd` + `play_on_pc.cmd`) is the practical playable-fps route.
- **Startup time (improved)**: the ~11-12 min deterministic table-init job loop is now skippable via
  the validated `PBS3` init-table snapshot (`PB_INIT_CACHE`, auto-enabled by `play_native.cmd` when
  `.runtime-data/init_snap.bin` exists). It captures only the 4 KiB guest pages written by the init
  jobs (`0x52ef94` -> `0x39af9c`) plus allocator state, restores them in 0.2 s at the init thread
  entry `0x50b494`, patches that entry to `ret` and sets `0x4537a644=1`. Load validation: 0 asserts/
  faults/UCERR, `table init ready after 0 wait(s)`, `vkQueuePresentKHR x973` over a 150 s hold.
  Sustained fps is unchanged (~7 fps, still TCG-bound); `PB_NO_INIT_CACHE=1` forces a cold init.
- **Audio**: OpenSLES is now implemented with a real WinMM `waveOut` 48 kHz stereo 16-bit sink;
  `slCreateEngine` succeeds and the buffer-queue callback drives continuous `Queue.Enqueue`
  (verified to `#1200`, 0 faults). Output is the guest's PCM stream, not a simulated tone.
- **Java-side services** beyond the lifecycle and input events return neutral values (cloud save, Play
  Games, billing, ads, share, `getWindowInsets` details, etc.). The engine tolerates them so far.
- **Surface size vs window**: the surface is reported at the bridge window's client size (1264x681) and
  the swapchain matches; there is no fullscreen/borderless mode yet, and the window has no resize hook.
- **Input coverage**: single-pointer touch (mouse) plus a small Windows-VK → Android-keycode map;
  multi-touch, gestures, text input (`onTextInputEventNative`) and gamepad axes are not wired. Synthetic
  events have no historical samples (`getHistorySize() == 0`).
- **Stability**: an earlier build hit an engine `__assert2` in `TBufferMem::_BufferMemAlloc` after the
  swapchain was destroyed/recreated during the hold (the engine re-read a stale `VkDevice` global);
  after the scheduler fixes that path has not reproduced in the clean holds (90 s without input, 75 s
  with input, 240 s with input and 9 rendered frames), but it is not proven fixed for long sessions.

## Comparable projects and the fps ceiling

Research on open-source projects doing the same job (user-mode ARM64 -> x86_64 translation of a
real application on Windows) confirms the ceiling measured above:

- **DarwiniOS** (iOS app emulator on Windows, 2026): a user-mode C++ process built on a modified
  **Dynarmic** JIT with **fastmem** (a 4 KiB-granular flat page table so guest loads/stores compile
  to native host `mov`), `svc` dispatch channels and a guest-arena layout. Its own numbers report a
  **4-6x** dynamic-translation throughput gap vs native x86_64 (time to first frame 18-24 s vs
  4.7-6.6 s native) - far better than QEMU/Unicorn TCG, but still several times slower than native.
- **yuzu / Ryujinx**: ARM64 console emulators on x86_64 using **Dynarmic** (C++) and **ARMeilleure**
  (C#) respectively; both run multiple guest threads on host cores with one JIT instance per core
  over shared host memory.
- **Android emulator + libndk_translation**: Google's proprietary ARM64->x86_64 translator inside
  the x86_64 system image (`ro.dalvik.vm.native.bridge=libndk_translation.so`), running under WHPX/
  AEHD hardware virtualization with GPU passthrough. This is the route that reaches 10-30 fps on
  this PC, and why `scripts/enable_emulator_accel.cmd` + `play_on_pc.cmd` exist.
- **APKStart** (open source): a Windows runner built on the Android emulator + Android x86_64
  image with ndk_translation and WHPX/AEHD - same dependency on a hypervisor.

Even a full Dynarmic port of this runtime would be a multi-week C++ rewrite and would land at
roughly 0.2-0.6 fps for this title (loading included), not 10-30 fps; the emulator path is the only
practical route to playable frame rates. Within the Unicorn runtime the remaining Python + bridge
overhead is ~10% of wall time (`vk_bridge.call` is ~4.2 s of a 91 s hold, mostly native Vulkan work
inside `vkb_dispatch_args`), so further micro-optimisation cannot change the frame rate materially.

## Artefacts

| Path | What |
|---|---|
| `runtime/a64runtime.py` | user-mode aarch64 runtime (ELF load + RELR, import/JNI/POSIX/ALooper shims, free-list heap, cooperative scheduler, GameActivity lifecycle driver, Java event object model, input injection, native stubs wiring, `--show-window`/`--hold`/`--autotouch`/`--capture-dir`) |
| `runtime/arm64_stubs.py` | hand-assembled aarch64 stubs for hot imports (all twelve enabled by default), with a cooperative yield gate and a large-size slow path to the Python thunk |
| `tools/native_stubs_selftest.py` | semantic selftest for the native stubs (no local copy of the title required) |
| `tools/stub_fuzz.py` | differential fuzz harness for the native stubs (callee-saved regs, slow-path boundary, overlap, yield gate) |
| `tools/astc_fuzz.cpp` | standalone stress/fuzz harness for the ASTC decoder (`astc_decomp.cpp`) |
| `runtime/disasm.py` | small Capstone disassembly helper for runtime addresses in `libpayback3.so` |
| `runtime/vk_bridge.py` | Vulkan bridge Python side: native DLL delegation with guest-memory callbacks and mirror allocator, window show/pump/input helpers, pure-Python fallback |
| `runtime/vk_bridge/vk_bridge.cpp` | native x64 Vulkan bridge (98 entry points, ASTC→RGBA8 substitution, guest-heap mirrors, synthetic proc addresses, window + input queue) |
| `runtime/vk_bridge/build.bat` | x64 build script with MSVC / g++ / clang++ auto-detection |
| `play_native.cmd` | one-command launcher for the native runtime + bridge window |
| `analysis/native_runtime.log` | full log of the last `--call all` run (tracked evidence) |
| `analysis/native-runtime.md` | this document |

`runtime/a64runtime.py` needs the local copy of `extracted/` (library + assets) and the Python
packages in `requirements.txt` (Unicorn 2.1.4, Capstone 5.0.7); they are not committed (`tools/pylib/`
is a gitignored local install target; see `AGENTS.md` and `NOTICE`).

AI assistance: OpenCode · DeepSeek-V4.1-Flash-1214 · wrote the user-mode aarch64 runtime prototype, the free-list heap, the cooperative scheduler, the Java event model / input injection and the `--show-window`/`--hold`/`--autotouch` modes, and refreshed this document
