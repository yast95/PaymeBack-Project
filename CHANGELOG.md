# Changelog

All notable changes to this project are recorded here. Format follows
[Keep a Changelog](https://keepachangelog.com/). Until the first tagged
release this file is a stub: early history is summarized in
`analysis/playability-log.md`, and the repository's initial commit contains
the C loader harness, the Unicorn runtime prototype and the Vulkan bridge.

## Unreleased

### Performance
- `runtime/arm64_stubs.py`, `runtime/a64runtime.py`: `pthread_getspecific` now resolves to a
  hand-assembled aarch64 stub reading a 64 KiB guest-memory thread-specific table (with a
  cooperative yield gate and a slow-path fallback for unusual keys); `pthread_setspecific` and
  thread exit keep the table in sync. The long scheduler profile showed `__emutls_get_address`
  responsible for 10.4 M productive PC samples and 24.8 M `pthread_getspecific` thunk calls
  (56% of productive CPU and the main source of the 4.57% profiler overhead in the 3942 s run).
  With the native stub, the symbol disappears from the top import thunks, spin-wait on it is gone,
  and profiler overhead on a 90 s run drops from 0.320% to 0.189%.

### Added
- `runtime/a64runtime.py`: opt-in scheduler profiler (`--profile` / `PB_PROFILE=1`,
  `PB_PROFILE_DIR`, `PB_PROF_SAMPLE_US`). Reports per-guest-thread emulation time, PC samples
  (slice boundaries and import-thunk caller LR), blocked waits by `wait_kind` separated from
  short-slice spin-wait loops, FPS from `vkQueuePresentKHR`, and measured profiler self-overhead
  in two phases (`prof_loading.txt` until the world completion marker, then `prof_render.txt`).
  Overhead measured at 0.32% over a 92.6 s run. Also adds `PB_WATCH_TABLE=1` narrow write watch
  on the two NULL table pointers seen in the post-signature streaming crash.
- `runtime/a64runtime.py`: versioned init-job output cache (`PB_JOB_CACHE`, `PB_JOB_CACHE_MODE`).
  Keys include the SHA-256 of `libpayback3.so` and the input checksum; cached entries use a v2
  format and every loaded entry is verified against a normal computation on first use (plus
  periodic drift checks), replacing mismatches with freshly computed output. Still opt-in and
  off by default.
- `runtime/arm64_stubs.py`: hand-assembled aarch64 implementations of the hottest imported libc/libm
  functions (`expf`, `sincosf`, `sinf`, `cosf`, `powf`, `memcpy`, `memmove`, `memset`, `memcmp`,
  `strncmp`, `strlen`, `strcmp`), mapped outside the hooked thunk page so calls run in Unicorn's
  TCG engine with no Python round-trip. `Runtime.load_elf` and `dlsym` resolve those symbols
  straight to the native code. `sinf`/`cosf` share the `sincosf` body via a PC-relative `bl` with
  a 16-byte aligned frame; `powf` uses double-precision `2^(y*log2(x))` with a degree-16 log2
  Taylor polynomial, degree-9 exp2 polynomial, C99 special cases and odd/even sign for negative
  bases. The libc stubs carry a periodic yield gate (a shared 32-bit counter at `YIELD_COUNTER_ADDR`,
  tail-branching to a dedicated per-stub thunk every 512 calls) so they keep the scheduler's
  cooperative time-slicing tick without starving the asset-streamer threads; large copies still
  tail-call the host Python thunk via their slow-path slot. `PB_NATIVE_STUBS=all|name1,name2` and
  `PB_NO_NATIVE_STUBS=1` select stubs for experiments. Start-up (`onSurfaceChangedNative`) dropped
  from ~133 s to ~75 s with the libm-only set, and to ~43 s with the yield-gated libc stubs enabled
  by default (Python import hooks per session fell from ~962 k to ~98 k). In a 240 s hold the
  game's ~2.2 M `powf`/`sinf` calls from the 900 s run no longer appear in Python import counts.
- `tools/native_stubs_selftest.py`: semantic selftest for every native stub (20,000 random `expf`
  values, 5,000 `sincosf` values, `sinf`/`cosf`/`powf` sweeps, memory/string edge cases, AAPCS64
  callee-saved register survival, large-size slow path through the Python thunk, GOT relocation
  targets, default stub selection, and the yield gate's counter reload / x0 survival / memcpy
  correctness).
- `tools/stub_fuzz.py`: differential fuzz harness comparing every native stub against Python
  reference semantics with randomized callee-saved registers, overlapping `memmove`, slow-path
  boundary sizes and randomized yield-counter sequences (2,796 checks in the default sweep).
  Wired into `scripts/verify.ps1` (step 4) and CI.
- `tools/astc_fuzz.cpp`: standalone stress/fuzz harness for `runtime/vk_bridge/astc/astc_decomp.cpp`
  (structured + random 128-bit blocks across all block dimensions and both sRGB modes, canary
  overrun check). 300,000 blocks: 0 crashes, 0 overruns, blank sentinel always rejected.
- `--capture-dir DIR` (runtime) / `PB_CAPTURE_DIR` + `PB_CAPTURE_MAX` (bridge): before every present
  the bridge reads the presented swapchain image back and writes a 24-bit BMP (`vk_0001.bmp`, ...) —
  the engine's real Vulkan output for evidence. The layout barrier before `CmdCopyImageToBuffer`
  now sets `srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT` so render-pass colour writes are flushed
  (a zero source access mask left captured frames black on some drivers); `PB_DEBUG_CLEAR` forces
  an opaque red clear for capture-path diagnostics. `vkb_capture_window(path)` (GDI BitBlt of the
  bridge window) added for local diagnostics only.
- Image-view, render-pass and framebuffer records in the bridge (`g_state.image_views`,
  `render_passes`, `framebuffers`), plus per-image render-pass counters for capture diagnostics
  (`renderPassesTargetingImage`, `lastFramebuffer`, `nonzeroPixels`, `maxChannel`, `sumRgb`);
  `PB_VK_LOG_ALL=1` disables call-log throttling and `PB_DEBUG_BLEND` forces opaque, no-cull,
  no-depth pipeline state for diagnosis.
- `PB_WINDOW_W` / `PB_WINDOW_H` set the bridge window's client size, and `PB_SURFACE_W` /
  `PB_SURFACE_H` override the reported surface and swapchain extent so the game can render at its
  full 2400x1080 design resolution even on a smaller desktop (the compositor clips presentation).
- Dynamic viewport/scissor scaling: the engine sets a fixed 2400x1080 viewport/scissor regardless of
  the surface size, so with the default 1264x681 window its UI was cropped off-screen and captured
  frames looked all black. The bridge now uniformly scales a viewport/scissor larger than the
  swapchain down to fit (letterboxed; disable with `PB_NO_VIEWPORT_SCALE=1`). With this fix the
  default window shows the engine's own loading screen (orange gradient bar and spinner on a black
  background) in swapchain-readback captures, confirming the draw/present path is functional.
- Deferred ASTC copies in the bridge: a `vkCmdCopyBufferToImage` into an ASTC-substituted image can be
  split out of the guest command buffer, read back and decoded at `vkQueueSubmit` time
  (`split_for_deferred_astc` / `execute_deferred_astc`, command-buffer segmentation and state replay).
- `HOLD` log lines now include a compact thread map (`name=R|B(kind)@pc`) for the scheduler.
- `LICENSE` (MIT, project source) and `NOTICE` (Unicorn GPLv2, Capstone BSD,
  host Vulkan driver loaded dynamically; third-party packages are not
  redistributed in this repo).
- `requirements.txt` pinned to `unicorn==2.1.4` and `capstone==5.0.7`.
- `tools/vk_coverage.py`: reports Vulkan bridge coverage against the imported
  `vk*` symbols in `analysis/deps.txt` (98 handlers, 93 of 93 imported covered,
  0 missing; `--check` passes). `--list` lists handlers.
- `play_native.cmd`: one-command launcher for the native runtime + bridge window
  (`--hold`, `--autotouch` pass-through; finds `py -3` or `python`).
- `scripts/verify.ps1`: one-shot local verification (Python byte-compile,
  Vulkan coverage, native aarch64 stubs selftest in quick mode, C harness
  configure/build/ctest); `-SkipC` for non-Windows.
- `.github/workflows/ci.yml`: CI on push/PR running the C harness on Windows,
  the Python tools, and repository hygiene checks (no tracked binaries or
  local-only directories, no absolute user paths in tracked text).
- `.gitattributes`: LF normalization for text files, binary marking for
  binaries, byte-for-byte preservation of `analysis/*.log`.
- `runtime/a64runtime.py`: validated init-table snapshot (`PBS3`) that cuts the ~11-12 min
  deterministic table-init job loop to a 0.2 s restore. In `PB_INIT_CACHE_MODE=save`, hooks on the
  job dispatcher (`0x52ef94`) and worker return (`0x39af9c`) record only the 4 KiB guest pages
  written by those jobs into a zlib-compressed snapshot (`PBS3` magic, allocator state + coalesced
  page runs, ~20.5 MB). In `load`, the restore is deferred until the init thread entry `0x50b494`
  (preserving fresh `JNI_OnLoad`/`RegisterNatives` startup state), injects the pages, patches
  `0x50b494` to `ret`, and sets the table-init flag `0x4537a644=1`. Validated load: `[CACHE]
  restored ... (0.2s, 30.3 MB in 8 runs)`, `[WAIT] table init ready after 0 wait(s)`, 0 asserts/
  faults/UCERR, `vkQueuePresentKHR x973` over a 150 s hold, audio enqueue `#1200`. `play_native.cmd`
  auto-enables the snapshot when `.runtime-data/init_snap.bin` exists; `PB_NO_INIT_CACHE=1` forces
  a full cold init and `PB_INIT_CACHE_MODE=save` regenerates it.
- `runtime/a64runtime.py`: OpenSLES shim + real WinMM `waveOut` audio output. `slCreateEngine` and
  the `SL_IID_*` interface IDs now resolve to a full object/vtable model matching AOSP
  `OpenSLES.h`/`OpenSLES_Android.h`; a 48 kHz stereo 16-bit `waveOutOpen` sink plays the guest's
  PCM buffers and `_tick_audio()` recycles completed `WAVEHDR`s while firing the engine's
  `Queue.RegisterCallback` (`0x40114010`) on a new guest thread so `Queue.Enqueue` continues.
  Verified: `waveOutOpen OK: 48000 Hz, 2 ch, 16 bit`, `Queue.Enqueue #11700` over a 1202 s hold,
  0 faults.
- `--log FILE` (runtime) and `PB_CAPTURE_START` / `PB_CAPTURE_STRIDE` (bridge): experiment-only
  diagnostics so long runs can redirect the log away from the versioned `analysis/native_runtime.log`
  and sample presented frames across the whole session instead of only the first `PB_CAPTURE_MAX`.
- `PB_JAVA_RET` (runtime, opt-in, off by default): override neutral Java method returns during
  experiments, e.g. `PB_JAVA_RET="GMS_isSignedIn=1,ANDROID_GetAdViewed=1"`. Setting
  `GMS_isSignedIn=1` triggers the title's periodic `Backup.sav`/`Payback.ini` save-initialisation
  path (5,433 frames / 900 s, 0 faults), but the startup splash/spinner still does not transition
  to the menu, so the remaining gate is likely an online/account service.

### Fixed
- `runtime/a64runtime.py`: thread/TLS/stack slot exhaustion. `new_thread()` previously assigned
  monotonically increasing tids without ever recycling them, so the thousands of short-lived helper
  threads spawned during startup and gameplay eventually pushed the TLS pointer
  (`TLS_BASE + 0x1000 + tid*0x4000`, 256 slots) and stack pointer
  (`STACK_BASE + ... - tid*THREAD_STACK`, 256 slots) out of their mapped regions, causing
  `UC_ERR_WRITE_UNMAPPED` at tid 1561 (~20 min). Exited tids are now recycled through a min-heap
  (`free_tids`), exited `Thread` objects (with their return value) are kept in a bounded
  `dead_threads` map so `pthread_join` still works, and each recycled TLS block is zeroed.

### Changed
- `runtime/a64runtime.py`: `PB_WAIT_INIT` / `PB_WAIT_WORLD` now wait for the world completion marker
  `[0x44920a4]==0x3f7fbe77` in addition to the record count, and `qsort` reuses one comparator guest
  thread per sort with a live-register fast path (~15x faster sorts). Profiler periodic `emu_start`
  preemption is diagnostic-only (`--profile-preempt` / `PB_PROF_PREEMPT=1`) and off by default:
  finite Unicorn timeouts on the patched Windows LTCG build alter guest state during Vulkan init.
- `scripts/play_on_pc.ps1`: detects when the game process has died 3 s after launch and prints the PairIP
  license-check diagnosis from logcat; falls back to `Process.Start` when `Start-Process` throws on
  duplicate-case environment variables. When emulator acceleration is missing it invokes
  `scripts/enable_emulator_accel.cmd` automatically (UAC prompt) instead of only printing instructions;
  when acceleration is available it starts the emulator with `-gpu host`, `-memory 4096` and the AVD's
  core count for maximum frame rate (`-Gpu`, `-MemoryMB`, `-Cores` override). New `-AccelOff` switch
  boots under QEMU TCG instead (forces `-gpu swiftshader_indirect`, skips `-cores`, default boot
  timeout 1800 s); diagnostic only, see Known state.
- `scripts/enable_emulator_accel.cmd`: when the AEHD package is not yet in the SDK, the elevated
  branch now downloads `aehd-windows_v2.2.zip` from `dl.google.com/android/repository` and extracts it
  to `extras\google\Android_Emulator_Hypervisor_Driver` before calling `silent_install.bat`, then
  falls back to `dism /online /enable-feature /featurename:HypervisorPlatform` (reboot).
- `runtime/vk_bridge.py`: cached the native dispatch function, ctypes array types, encoded symbol
  names and output buffer in `VulkanBridge.call` (measured: unchanged, the 4.2 s spent there is
  native Vulkan work inside `vkb_dispatch_args`, not Python overhead).
- `analysis/native-runtime.md`: added a "Comparable projects and the fps ceiling" section
  (DarwiniOS/Dynarmic fastmem 4-6x gap, yuzu/Ryujinx, libndk_translation, APKStart) and the
  measured 88% TCG / 10% Python hold breakdown.
- Native runtime guest heap enlarged from 512 MB to **2 GB** (`HEAP_SIZE=0x8000_0000`,
  stack region moved to `0xD000_0000`, exit sentinel to `0xF000_0000`): a 900 s hold previously
  died at ~440 s with `[HEAP] heap exhausted: need 157270944 bytes`; with 2 GB it runs the full
  900 s, peaks at 607 MB heap, presents 239 frames (60 captured), issues 1,184 `vkCmdDraw` /
  237 `vkCmdDrawIndexed`, completes 269 deferred ASTC uploads and reports 0 faults / 0
  unimplemented imports. `verify.ps1` is now a 5-step suite (stub fuzz added) and CI runs the
  stub fuzz too.
- `runtime/arm64_stubs.py`: `sincosf` now returns NaN for both components on ±inf input (C99);
  found by the new fuzz harness.
- `tools/pylib/` untracked (`git rm -r --cached`): downloaded Python packages
  and native binaries are now installed via `requirements.txt` and the
  directory is gitignored. Local copies on disk are unaffected.
- `README.md` rewritten with an honest status table for the three paths
  (emulator pipeline, Unicorn runtime + Vulkan bridge, C loader harness).
- `AGENTS.md` cleaned up (stray preamble/footer removed; package/Activity
  identifiers allowed where `adb`/scripts require them).
- Tracked logs redacted: local absolute user paths replaced with
  `<project-root>`.
- Pure-Python Vulkan fallback in `runtime/vk_bridge.py` frozen as
  fallback-only (8 handlers); new `vk*` translations go in
  `runtime/vk_bridge/vk_bridge.cpp` only.
- Native runtime (`runtime/a64runtime.py`): guest heap replaced by a 512 MB
  best-fit free-list allocator (coalescing, splitting, live/peak counters);
  memory layout reworked (4 MB TLS, 512 MB heap at `0x50000000`, 512 MB shared
  stack region at `0x70000000`). Cooperative scheduler hardened: recursive
  mutex counts, rwlock/spinlock ownership and waiters, real
  `pthread_barrier_init/wait`, cond-wait mutex re-acquisition, and cooperative
  time-slicing at import-stub boundaries (every 512th import call) so decode
  workers cannot starve other threads. Added `sincos`, `remove`,
  `APerformanceHint_*` no-ops, LCG `rand`/`srand`, `_fast_expf`; `__assert2`
  diagnostics log file/line/function/expression; `PB_WATCH_ADDR`/`PB_WATCH_LEN`
  memory-write watch.
- Native runtime window/hold modes: `--show-window` (shows the bridge's Win32
  window), `--hold SECONDS` (`0` = until window closed/Ctrl+C; pumps Win32
  messages, reports runnable threads/vk calls/heap/input events every 10 s),
  `--autotouch` (synthetic tap every 5 s), `--surface-size WxH`.
- Input injection: `Runtime.send_touch()` / `Runtime.send_key()` emulate the
  Java `GameActivity.onTouchEventNative` / `onKeyDownNative` / `onKeyUpNative`
  calls (stack arguments and `s0`/`s1` floats included); the JNI shim now
  answers `Call*MethodV`/`Call*MethodA` on fake `MotionEvent`/`KeyEvent`
  objects (stable method IDs, AAPCS64 `va_list` and `jvalue` parsing, all
  coordinate/axis/pointer/time/history getters). Window mouse left button =
  touch down/drag/up, right button = Android BACK, keyboard mapped to Android
  key codes.
- Native Vulkan bridge (`runtime/vk_bridge/vk_bridge.cpp`): extended from 29 to
  98 handlers covering all 93 imported `vk*` symbols (pipelines, descriptors,
  buffers/images/views/samplers, render passes, command recording, queries);
  ASTC→RGBA8 guest-image substitution with CPU block decoding (vendored
  `astc_dec`, Apache-2.0); `VkPipelineShaderStageCreateInfo` guest→host fix-up;
  new exports `vkb_show_window`, `vkb_pump_messages`, `vkb_poll_input`,
  `vkb_client_size`; window input queue in the WndProc; shutdown summary and
  ASTC counters. Bridge window shown with title "PaymeBack aarch64 runtime".
- Native Vulkan bridge (`runtime/vk_bridge`): `vkMapMemory` now serves mapped device memory
  through guest-heap mirrors (host pointer never exposed; sync on map/unmap/flush/invalidate,
  mirror pool reuse), `vkb_shutdown` destroys tracked swapchains and unmaps/frees tracked
  allocations, the shutdown summary reports format/memory/swapchain/mapping counters, and
  `vkGetDeviceFaultInfoEXT` has a clean stub. Unknown `vk*` calls keep the first 20 calls per
  name unthrottled; `VK_ERROR_INITIALIZATION_FAILED` is `-3`.

### Known state
- Native runtime path: boots the title's real arm64 engine to full graphics
  initialisation through the Vulkan bridge (98 handlers, 100% of imported `vk*`
  symbols; 938 graphics + 34 compute pipelines; ASTC→RGBA8 texture
  substitution; swapchain acquire/present), shows a real Win32 window, accepts
  real mouse/keyboard input (`onTouchEventNative`/`onKeyDownNative` return
  handled), and completes a clean **900 s** hold: 2,510,619 import calls,
  239 presents / 60 captured frames, 1,184 `vkCmdDraw` + 237 `vkCmdDrawIndexed`,
  269 deferred ASTC uploads, heap peak 607 MB of 2 GB, 0 faults / 0
  unimplemented imports. It is still on the loading screen (progress bar +
  spinner filling steadily across captured frames) at roughly 0.08 fps under
  Unicorn emulation; OpenSLES audio is unsupported and most Java gameplay
  services return neutral values. Long-session stability beyond 900 s and the
  earlier stale-`VkDevice` assert after swapchain recreation are not proven
  fixed. The 366,586 rejected ASTC blocks in the 900 s run are blank sentinel
  blocks in compute-generated textures (zero-filled, no crash) and their visual
  impact is not yet verified.
- Startup sync and speed (native path): the engine's one-time lookup-table init (`t20`, ~11 min in
  emulation) and world generation (`t27`) must complete before the main thread's
  `ROAD_CheckWorldSignature` check, otherwise the signature assert fires on an empty record table.
  `PB_WAIT_INIT=1` / `PB_WAIT_WORLD=1` (on by default) park `t1` until the init-ready flag and the
  world record table are populated. `runtime/a64runtime.py` now selects the locally patched LTCG
  Unicorn DLL (`tools/unicorn_local/unicorn.dll`, ~7% faster, `PB_UNICORN_UPSTREAM=1` to override).
  A **1,800 s** hold with synthetic input and frame capture (`.tmp/definitive.log`) completed with
  **0 asserts, 0 faults, 0 UCERR, 0 deadlocks**, 8,046 presents over ~1,115 s of active rendering
  (**~7.2 fps** once the world is built), ~497,793 `vk*` calls, 0 unimplemented imports, and 40
  captured frames showing the title's animated logo/spinner — a substantial improvement over the
  earlier ~0.08 fps loading-screen figure. The remaining ~11 min startup and the ~7 fps ceiling are
  both TCG-bound (vector temps disabled on Windows); `PB_JOB_CACHE` is an experimental opt-in job
  output cache that is not enabled by default because init job writes depend on evolving global state.
- Emulator path (`play_on_pc.cmd`): acceleration is now **enabled** (AEHD 2.2 installed by the user,
  `emulator -accel-check` → `accel: 0`, cold boot 57.5 s, host GTX 1650 Vulkan detected). The launcher
  installs all 20 splits and starts `PaybackActivity`, but the APK is wrapped with Google Play **PairIP**:
  `LicenseClient: Local install check failed due to wrong initiating package.` → licensing service → Play
  Store `No account found.` → `System.exit(0)` ~2 s after start. A sideloaded install without a signed-in
  Play account cannot pass this DRM check; play on the emulator requires signing in to Play with an account
  that owns the title and installing from Play. `play_on_pc.ps1` now detects the dead process 3 s after
  launch and prints this diagnosis, and falls back to `Process.Start` when `Start-Process` fails on
  duplicate-case environment variables (`HTTPS_PROXY` + `https_proxy`). The `-AccelOff` TCG fallback still
  does not boot (SwiftShader survives, vCPU never runs).
