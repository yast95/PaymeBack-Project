@echo off
rem Wrapper so the project script runs even when PowerShell execution policy is Restricted.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\play_on_pc.ps1" %*
