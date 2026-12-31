@echo off
setlocal
rem play_native_fast.cmd - lancement "vitesse max" (NOTES 19.58/19.59)
rem   PB_FAST=1        : logger runtime silencieux (pas de print/flush par ligne)
rem   PB_LOG_SILENT=1  : ne meme plus ecrire les categories non essentielles
rem   PB_VK_QUIET=1    : le bridge ne logue plus chaque appel vk* (gain CPU)
rem   PB_FPS=1         : le bridge logue [FPS] FPSLOG presents=... fps=... toutes les 5 s
rem   PB_FRAME_COUNT=1 : compteur de frames leger (champ frames=/fps= dans [HOLD])
rem   PB_POKE_REL     : (optionnel) contournement de l'ecran de chargement
rem                      NOP du reset de progression (0x40313a70) + poke progression=1
rem                      -> evenement 5 -> st=5 (voir NOTES 19.57/19.58/19.59)
rem Usage : play_native_fast.cmd [args...]   ex: play_native_fast.cmd --hold 60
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
set "PB_FAST=1"
set "PB_LOG_SILENT=1"
set "PB_VK_QUIET=1"
set "PB_FPS=1"
set "PB_FRAME_COUNT=1"
set "PB_HEAP_MB=4608"
if not defined PB_POKE_REL (
  set "PB_POKE_REL=0x40313a70:0xd503201f:12;0x430560f0:1:20"
)
if "%~1"=="" (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 3600 --enable-vk-bridge --show-window --hold 0
) else (
  %PY% "%ROOT%runtime\a64runtime.py" --call all --timeout 3600 --enable-vk-bridge --show-window %*
)
exit /b %ERRORLEVEL%
