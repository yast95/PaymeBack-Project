# PaymeBack-Project

Work toward running an arm64-v8a Android title (custom C++ engine, Google
GameActivity, Vulkan, OpenSLES) on a Windows x86_64 PC. This repository is
source-only: it contains no game files, archives, extracted libraries or
assets. Supply your own legitimate local copy of the title under `extracted/`
(see `AGENTS.md`). Discord: https://discord.gg/ndUCe5fRTj

## Status: three paths, only one plays today

| Path | What it is | Reality check |
|---|---|---|
| `scripts/play_on_pc.ps1` (+ `play_on_pc.cmd`) | Android emulator (x86_64 AVD with ARM translation) install/launch pipeline | **The only path that can actually play the title today.** Requires emulator hardware acceleration (Windows Hypervisor Platform or AEHD, Administrator step) — see `PLAY_ON_PC.md`. Not yet verified end-to-end on a booted emulator. |
| `runtime/a64runtime.py` + `runtime/vk_bridge/` | User-mode aarch64 runtime (Unicorn) that executes the game's real native code directly on the PC CPU, plus an opt-in Vulkan bridge (`vk_bridge.py` / native `vk_bridge.cpp`) | Analysis prototype, **not playable**. It boots the engine (`.init_array`, `JNI_OnLoad`, GameActivity lifecycle, asset loading) and stops at the Vulkan wall: the native bridge translates 29 entry points (24 of the 93 imported by the game); swapchain *submission/presentation*, pipelines, descriptors and all `vkCmd*` recording are not implemented, so no frame is ever drawn. Details: `analysis/native-runtime.md`, `analysis/vk-bridge.md`. |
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

Play via emulator (the real way to play today): double-click `play_on_pc.cmd`.
Full instructions and the one-time Administrator step: `PLAY_ON_PC.md`.

Run the aarch64 analysis prototype against your local `extracted/` copy
(without the flag, Vulkan returns `VK_ERROR_INCOMPATIBLE_DRIVER`):

```
python runtime\a64runtime.py --call all --timeout 25
python runtime\a64runtime.py --call all --timeout 25 --enable-vk-bridge
```

Contributing rules (one change per branch, evidence requirements, validation
stages): `AGENTS.md`. Changes: `CHANGELOG.md`.

## Verify

Everything that can be checked without a local copy of the title:

```
powershell -ExecutionPolicy Bypass -File scripts\verify.ps1
```

It byte-compiles the Python sources, reports Vulkan bridge coverage against
`analysis/deps.txt` (`python tools\vk_coverage.py`), then configures, builds
and runs the C harness tests. `-SkipC` skips the C part on non-Windows hosts.

CI runs the same checks on every push and pull request (`.github/workflows/ci.yml`).
