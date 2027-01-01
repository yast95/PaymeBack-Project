@echo off
setlocal
rem play_native_fast.cmd - fast native launch profile
rem   PB_BACKEND=dynarmic   : use the Dynarmic AArch64 JIT backend
rem   PB_RAMP_FIX=1         : enable the loader-release / title-ramp soft hooks
rem   PB_RAMP_HOLD=1        : hold the title screen until first input, then drain
rem   PB_RAMP_MENU_ST=0     : keep the alternate menu state redirect disabled
rem   PB_MENU_FIX=0         : keep the older menu jump patch disabled
rem   PB_PRESENT_MODE=immediate : request immediate present mode (mailbox fallback)
rem   PB_FAST=1             : quiet runtime logging
rem   PB_LOG_SILENT=1       : suppress non-essential log categories
rem   PB_VK_QUIET=1         : bridge does not log every vk* call
rem   PB_FPS=1              : bridge logs [FPS] FPSLOG lines every 5 s
rem   PB_FRAME_COUNT=1      : light frame counter in [HOLD]
rem   PB_POKE_REL           : optional progression-reset bypass poke
rem Usage : play_native_fast.cmd [args...]   e.g. play_native_fast.cmd --hold 60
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
set "PB_RAMP_FIX=1"
set "PB_RAMP_HOLD=1"
set "PB_RAMP_MENU_ST=0"
set "PB_MENU_FIX=0"
set "PB_FAST=1"
set "PB_LOG_SILENT=1"
set "PB_VK_QUIET=1"
set "PB_FPS=1"
set "PB_FRAME_COUNT=1"
set "PB_HEAP_MB=4608"
if not defined PB_PRESENT_MODE set "PB_PRESENT_MODE=immediate"
if not defined PB_POKE_REL (
  set "PB_POKE_REL=0x40313a70:0xd503201f:12;0x430560f0:1:20"
)
rem --hold 0 keeps the window open until closed; extra args may override it.
if "%~1"=="" (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 3600 --enable-vk-bridge --show-window --hold 0
) else (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 3600 --enable-vk-bridge --show-window %*
)
exit /b %ERRORLEVEL%
