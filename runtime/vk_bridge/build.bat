@echo off
rem Build runtime\vk_bridge\vk_bridge.dll (x64) with MSVC cl or g++/clang++.
rem Usage: runtime\vk_bridge\build.bat
rem No game or system files are modified; output stays in this directory.
setlocal EnableExtensions

set "DIR=%~dp0"
set "SRC=%DIR%vk_bridge.cpp"
set "OUT=%DIR%vk_bridge.dll"
set "OBJ=%DIR%vk_bridge.obj"
set "LOG=%DIR%build.log"

if not exist "%SRC%" (
    echo [vk_bridge] ERROR: source not found: %SRC%
    exit /b 1
)

rem Remove stale outputs so a failed build cannot masquerade as success.
if exist "%OUT%" del /q "%OUT%" >nul 2>nul
if exist "%LOG%" del /q "%LOG%" >nul 2>nul

set "VCVARS="
set "VSINSTALL="

rem 1) MSVC already on PATH with an initialised environment (INCLUDE/LIB set).
where cl >nul 2>nul
if errorlevel 1 goto :find_vcvars
if defined INCLUDE goto :msvc

:find_vcvars
rem 2) Locate Visual Studio with vswhere, then known BuildTools locations.
if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" (
    for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
)
if defined VSINSTALL if exist "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat"

if not defined VCVARS (
    for %%P in (
        "%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        "%ProgramFiles%\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        "%ProgramFiles%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
        "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
        "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
        "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
    ) do if not defined VCVARS if exist "%%~P" set "VCVARS=%%~P"
)

if defined VCVARS (
    call "%VCVARS%" >nul 2>nul
    where cl >nul 2>nul
    if not errorlevel 1 goto :msvc
)

rem 3) MinGW-w64 / clang++ fallback.
where g++ >nul 2>nul
if not errorlevel 1 goto :gpp
where clang++ >nul 2>nul
if not errorlevel 1 goto :clang

echo [vk_bridge] ERROR: no x64 C++ compiler found ^(cl, g++, clang++^).
echo [vk_bridge] Install Visual Studio Build Tools with the C++ x64 toolchain, or MinGW-w64/clang.
exit /b 1

:msvc
echo [vk_bridge] building with MSVC cl ^(x64^)
cl /nologo /LD /O2 /EHsc /std:c++17 /W3 /D_HAS_EXCEPTIONS=1 /Fe:"%OUT%" /Fo:"%OBJ%" "%SRC%" user32.lib gdi32.lib >"%LOG%" 2>&1
if errorlevel 1 goto :fail
del /q "%DIR%vk_bridge.lib" "%DIR%vk_bridge.exp" >nul 2>nul
goto :ok

:gpp
echo [vk_bridge] building with g++ ^(x64^)
g++ -shared -O2 -std=c++17 -static-libgcc -static-libstdc++ -o "%OUT%" "%SRC%" -luser32 >"%LOG%" 2>&1
if errorlevel 1 goto :fail
goto :ok

:clang
echo [vk_bridge] building with clang++ ^(x64^)
clang++ -shared -O2 -std=c++17 -o "%OUT%" "%SRC%" -luser32 >"%LOG%" 2>&1
if errorlevel 1 goto :fail
goto :ok

:fail
echo [vk_bridge] BUILD FAILED; compiler output follows:
type "%LOG%"
exit /b 1

:ok
if not exist "%OUT%" (
    echo [vk_bridge] BUILD FAILED: compiler reported success but %OUT% is missing
    exit /b 1
)
echo [vk_bridge] built %OUT%
exit /b 0
