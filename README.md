# PaymeBack-Project

Work toward running an arm64-v8a Android title (custom C++ engine, Google
GameActivity, Vulkan, OpenSLES) on a Windows x86_64 PC. This repository is
source-only: it contains no game files, archives, extracted libraries or
assets. Supply your own legitimate local copy of the title under `extracted/`
(see `AGENTS.md`). Discord: https://discord.gg/ndUCe5fRTj

## Status: three paths

| Path | What it is | Reality check |
|---|---|---|
| `scripts/play_on_pc.ps1` (+ `play_on_pc.cmd`) | Android emulator (x86_64 AVD with ARM translation) install/launch pipeline | **The full-play route**: real Android framework, real Vulkan (gfxstream), audio and input. Requires emulator hardware acceleration (Windows Hypervisor Platform or AEHD, Administrator step) — see `PLAY_ON_PC.md`. Not yet verified end-to-end on a booted emulator on this PC. |
| `runtime/a64runtime.py` + `runtime/vk_bridge/` (+ `play_native.cmd`) | User-mode aarch64 runtime (Unicorn) that executes the game's real native code directly on the PC CPU, plus the opt-in native Vulkan bridge (`vk_bridge.py` / `vk_bridge.dll`) | **Working interactive prototype.** Boots the engine (`.init_array`, `JNI_OnLoad`, GameActivity lifecycle, asset streaming), completes its whole Vulkan initialisation on the host GPU (98 handlers = 100% of the 93 imported `vk*` symbols, 938 graphics + 34 compute pipelines, ASTC→RGBA8 texture substitution, swapchain acquire/present), shows a real Win32 window (`--show-window`) that stays alive (`--hold 0`) and accepts mouse/keyboard input mapped to Android touch/key events. Hand-written aarch64 import stubs for the hot `libm`/`libc` calls (`runtime/arm64_stubs.py`, all twelve enabled by default with a cooperative yield gate, configurable via `PB_NATIVE_STUBS` / `PB_NO_NATIVE_STUBS`) cut start-up from ~133 s to ~43 s and reduced Python import hooks ~10x; a 2 GB guest heap lets a clean 900 s hold complete (239 presents / 60 captured frames, 1,184 `vkCmdDraw`, 0 faults); `--capture-dir DIR` records the presented frames as BMPs. After ~150 s of asset streaming the engine enters its render loop and draws real frames (9 render passes / 9 presents with `vkCmdDraw`/`vkCmdDrawIndexed` in a clean hold, 0 faults, 0 unimplemented imports). The bridge scales the engine's 2400x1080 dynamic viewport/scissor to the window so the whole UI fits; captured frames show the engine's own loading screen (orange gradient bar and spinner) on a black background. Still missing for a full session: ~0.1 fps under emulation, audio degraded (OpenSLES unsupported), Java gameplay services return neutral values, and some compute-generated ASTC textures are skipped. Details: `analysis/native-runtime.md`, `analysis/vk-bridge.md`. |
| `loader/` + `shims/` (C, CMake) | Symbol-inventory / diagnostic harness: loads `analysis/deps.txt`, registers implemented shims and 435 `[UNIMPL]` trampolines, validates config/VFS | **Cannot run game code.** Its only translation backend is `unavailable` (`loader/backend.c`); it executes zero ARM64 instructions. Useful for symbol accounting and smoke tests, not a port. Don't measure progress by shim count here. |

Evidence for every claim above is in `analysis/playability.md` (why a native
Windows build is impossible from the package), `analysis/native-runtime.md`
and `analysis/vk-bridge.md`.

## Setup

Python runtime (Windows, Python 3.11+):

```
pip install -r requirements.txt
```

Dependencies are pinned in `requirements.txt` (`unicorn==2.1.4`,
`capstone==5.0.7`) and are **not** vendored in this repo — `tools/pylib/` is
gitignored. See `NOTICE` for their licences (Unicorn is GPLv2). You also need
a legitimate local copy of the title extracted to `extracted/` (see
`scripts/extract_local.ps1`); nothing under `extracted/` is ever committed.

Vulkan bridge DLL (optional, Windows x64, needs MSVC Build Tools or g++/clang++):

```
runtime\vk_bridge\build.bat
```

C loader harness (Windows x64 only — CMake refuses other targets):

```
cmake -B build -S . && cmake --build build --config Release && ctest --test-dir build --output-on-failure
```

## Run

Play via emulator (full Android path): double-click `play_on_pc.cmd`.
Full instructions and the one-time Administrator step: `PLAY_ON_PC.md`.

Run the native user-mode runtime with the Vulkan bridge and its window
(needs `runtime\vk_bridge\vk_bridge.dll`, built by `runtime\vk_bridge\build.bat`):

```
play_native.cmd                       window visible until you close it (or Ctrl+C)
play_native.cmd --hold 60             run 60 seconds then exit
play_native.cmd --autotouch           also inject a synthetic tap every 5 seconds
play_native.cmd --capture-dir .tmp\caps  save presented frames as BMPs for inspection
```

or directly (Python 3.11+, e.g. `py -3`):

```
python runtime\a64runtime.py --call all --timeout 900 --enable-vk-bridge --show-window --hold 0
```

Without `--enable-vk-bridge`, Vulkan returns `VK_ERROR_INCOMPATIBLE_DRIVER` and the
engine stops at its graphics initialisation:

```
python runtime\a64runtime.py --call all --timeout 25
```

Contributing rules (one change per branch, evidence requirements, validation
stages): `AGENTS.md`. Changes: `CHANGELOG.md`.

## Verify

Everything that can be checked without a local copy of the title:

```
powershell -ExecutionPolicy Bypass -File scripts\verify.ps1
```

It byte-compiles the Python sources, reports Vulkan bridge coverage against
`analysis/deps.txt` (`python tools\vk_coverage.py`), runs the native aarch64 import-stub
self-test (`tools\native_stubs_selftest.py`, quick mode), then configures, builds
and runs the C harness tests. `-SkipC` skips the C part on non-Windows hosts.

CI runs the same checks on every push and pull request (`.github/workflows/ci.yml`).
