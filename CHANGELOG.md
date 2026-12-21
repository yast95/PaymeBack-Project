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
  `vk*` symbols in `analysis/deps.txt` (29 handlers, 24 of 93 imported covered,
  69 missing). `--list` lists handlers, `--check` fails when the table is empty.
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
- Native Vulkan bridge (`runtime/vk_bridge`): `vkMapMemory` now serves mapped device memory
  through guest-heap mirrors (host pointer never exposed; sync on map/unmap/flush/invalidate,
  mirror pool reuse), `vkb_shutdown` destroys tracked swapchains and unmaps/frees tracked
  allocations, the shutdown summary reports format/memory/swapchain/mapping counters, and
  `vkGetDeviceFaultInfoEXT` has a clean stub. Unknown `vk*` calls keep the first 20 calls per
  name unthrottled; `VK_ERROR_INITIALIZATION_FAILED` is `-3`.

### Known state
- Not playable on Windows through the native paths yet. Emulator path
  (`play_on_pc.cmd`) is the only playable route, pending the Administrator
  hypervisor step. See `analysis/vk-bridge.md` for the current Vulkan wall.
