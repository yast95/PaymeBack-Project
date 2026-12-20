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
