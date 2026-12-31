@echo off
setlocal
rem play_native_jit.cmd - Dynarmic ARM64->x64 JIT backend + menu-exit patch + C++ frame profiler.
rem   PB_BACKEND=dynarmic : use runtime\a64_jit\a64_jit.dll instead of Unicorn TCG
rem   PB_MENU_FIX=1       : 2-word loop patch skipping re-start + flag re-arm at st=5
rem   PB_PROF_CSV         : C++ frame CSV (1 line every PB_PROF_EVERY frames, default 60)
rem                         plus per-Vulkan-function sidecar *_vk.csv
set "ROOT=%~dp0"
set "PY="
where py >nul 2>nul && set "PY=py -3"
if not defined PY (
  where python >nul 2>nul && set "PY=python"
)
if not defined PY (
  echo Python 3.11+ was not found on PATH.
  exit /b 1
)
set "PYTHONIOENCODING=utf-8"
set "PB_BACKEND=dynarmic"
set "PB_MENU_FIX=1"
set "PB_FAST=1"
set "PB_LOG_SILENT=1"
set "PB_VK_QUIET=1"
set "PB_FPS=1"
set "PB_FRAME_COUNT=1"
set "PB_HEAP_MB=4608"
set "PB_PROF_CSV=%ROOT%pb_frame_prof.csv"
set "PB_PROF_EVERY=60"
set "PB_PROF_GPU=1"
if not defined PB_POKE_REL (
  set "PB_POKE_REL=0x40313a70:0xd503201f:12;0x430560f0:1:20"
)
if "%~1"=="" (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 3600 --enable-vk-bridge --show-window --hold 0 --capture-dir "%ROOT%.tmp\jit_caps"
) else (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 3600 --enable-vk-bridge --show-window --capture-dir "%ROOT%.tmp\jit_caps" %*
)
exit /b %ERRORLEVEL%
