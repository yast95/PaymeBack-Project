# Changelog

All notable changes to this project are recorded here. Format follows
[Keep a Changelog](https://keepachangelog.com/). Until the first tagged
release this file is a stub: early history is summarized in
`analysis/playability-log.md`, and the repository's initial commit contains
the C loader harness, the Unicorn runtime prototype and the Vulkan bridge.

## Unreleased

### Added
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
  Vulkan coverage, C harness configure/build/ctest); `-SkipC` for non-Windows.
- `.github/workflows/ci.yml`: CI on push/PR running the C harness on Windows,
  the Python tools, and repository hygiene checks (no tracked binaries or
  local-only directories, no absolute user paths in tracked text).
- `.gitattributes`: LF normalization for text files, binary marking for
  binaries, byte-for-byte preservation of `analysis/*.log`.

### Changed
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
  substitution; swapchain acquire/present), shows a real Win32 window and runs
  a clean 240 s hold with input injection working (`onTouchEventNative` returns
  handled); after ~150 s of asset streaming the engine enters its render loop
  and draws real frames (9 render passes / 9 presents with
  `vkCmdDraw`/`vkCmdDrawIndexed` in the latest run). Not a full playable session
  yet: ~0.1 fps under emulation, OpenSLES audio still unsupported, most Java
  gameplay services return neutral values. Long-session stability and the
  earlier stale-`VkDevice` assert after swapchain recreation are not proven
  fixed.
- Emulator path (`play_on_pc.cmd`) remains the full-play route; it still needs
  the one-time Administrator hypervisor step (`PLAY_ON_PC.md`).
