@echo off
setlocal
rem Launch the title through the user-mode aarch64 runtime + native Vulkan bridge.
rem Needs: Python 3.11+, a local extracted/ copy (scripts\extract_local.ps1) and
rem runtime\vk_bridge\vk_bridge.dll (built by runtime\vk_bridge\build.bat).
rem
rem   play_native.cmd                 window stays open until you close it (or Ctrl+C)
rem   play_native.cmd --hold 60       run 60 seconds then exit
rem   play_native.cmd --autotouch     also inject a synthetic tap every 5 seconds
rem   play_native.cmd --capture-dir .tmp caps  save presented frames as BMPs
rem Optional environment variables:
rem   PB_SURFACE_W=2400 PB_SURFACE_H=1080   render at the game's design resolution
rem   PB_WINDOW_W=2400 PB_WINDOW_H=1080     set the window client size
rem   PB_NO_INIT_CACHE=1                    skip the init-table snapshot (full ~11-12 min init)
rem   PB_INIT_CACHE_MODE=save               regenerate the init-table snapshot
set "ROOT=%~dp0"
set "PY="
where py >nul 2>nul && set "PY=py -3"
if not defined PY (
  where python >nul 2>nul && set "PY=python"
)
if not defined PY (
  echo Python 3.11+ was not found on PATH.
  echo Run it directly with your interpreter:
  echo   ^<python^> runtime\a64runtime.py --call all --timeout 900 --enable-vk-bridge --show-window --hold 0
  exit /b 1
)
if not exist "%ROOT%extracted\arm64\lib\arm64-v8a\libpayback3.so" (
  echo Missing extracted\arm64\lib\arm64-v8a\libpayback3.so.
  echo Run scripts\extract_local.ps1 against your own legitimate copy of the title first.
  exit /b 1
)
if not exist "%ROOT%runtime\vk_bridge\vk_bridge.dll" (
  echo Missing runtime\vk_bridge\vk_bridge.dll. Build it with runtime\vk_bridge\build.bat.
  exit /b 1
)
set "PYTHONIOENCODING=utf-8"
rem Validated init-table snapshot (PBS3): restores only the 4 KiB guest pages
rem written by the deterministic one-time table-init jobs (~30 MB) and skips
rem t20's ~11-12 min startup job loop. Verified clean (0 asserts/faults) with
rem .runtime-data\init_snap.bin. Auto-enabled when the snapshot exists; set
rem PB_NO_INIT_CACHE=1 to force a full cold init, or PB_INIT_CACHE_MODE=save
rem to regenerate the snapshot with the current local copy of the title.
if not defined PB_INIT_CACHE if not "%PB_NO_INIT_CACHE%"=="1" (
  if exist "%ROOT%.runtime-data\init_snap.bin" (
    set "PB_INIT_CACHE=%ROOT%.runtime-data\init_snap.bin"
    if not defined PB_INIT_CACHE_MODE set "PB_INIT_CACHE_MODE=load"
  )
)
rem Experimental init-job cache (opt-in): set PB_JOB_CACHE to a .bin path to
rem capture/replay deterministic init-table jobs. Disabled by default while
rem context-dependent jobs are still being validated.
if "%~1"=="" (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 900 --enable-vk-bridge --show-window --hold 0
) else (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 900 --enable-vk-bridge --show-window %*
)
exit /b %ERRORLEVEL%
