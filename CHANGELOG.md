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

### Known state
- Not playable on Windows through the native paths yet. Emulator path
  (`play_on_pc.cmd`) is the only playable route, pending the Administrator
  hypervisor step. See `analysis/vk-bridge.md` for the current Vulkan wall.
