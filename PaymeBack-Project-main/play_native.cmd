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
rem   PB_INIT_CACHE=<path>                  opt-in experimental init snapshot load
rem   PB_INIT_CACHE_MODE=save               capture an init-table snapshot (diagnostic)
set "ROOT=%~dp0"
set "PY="
where py >nul 2>nul && set "PY=py -3"
if not defined PY (
  where python >nul 2>nul && set "PY=python"
)
if not defined PY (
  echo Python 3.11+ was not found on PATH.
  echo Run it directly with your interpreter:
  echo   ^<python^> runtime\a64runtime.py --call all --timeout 3600 --enable-vk-bridge --show-window --hold 0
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
rem Persistent init-table snapshot (PBS4, see NOTES 19.30). OFF by default:
rem a cached run measured bridge access violations (vkUpdateDescriptorSets
rem reading a stale host pointer) that cold runs never show, because restored
rem BSS pages carry host Vulkan pointers from the snapshot process and the
rem 0x50b494 init thread's own heap side effects are skipped.
rem Opt in explicitly: PB_INIT_CACHE_MODE=save (one cold run writes
rem .runtime-data\init_snap.bin at the end of the table init) then
rem PB_INIT_CACHE_MODE=load (restores at 0x50b494 in ~0.2 s, skipping the
rem ~13 min CPU table-init phase only - NOT the loader-manager/Vulkan phase).
rem PB_NO_INIT_CACHE=1 forces a cold init.
rem Experimental init-job cache (opt-in): set PB_JOB_CACHE to a .bin path to
rem capture/replay deterministic init-table jobs. Disabled by default while
rem context-dependent jobs are still being validated.
if "%~1"=="" (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 3600 --enable-vk-bridge --show-window --hold 0
) else (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 3600 --enable-vk-bridge --show-window %*
)
exit /b %ERRORLEVEL%
