# build_a64_jit.ps1 - Build a64_jit.dll with MSVC + bundled CMake/Ninja (native PowerShell).
# Run from PowerShell:  powershell -ExecutionPolicy Bypass -File runtime\a64_jit\build_a64_jit.ps1
$ErrorActionPreference = "Continue"

$Dir = Split-Path -Parent $MyInvocation.MyCommand.Path
$VsBt = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools"
if (-not (Test-Path $VsBt)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $VsBt = (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)
    }
}

$MsvcVer = Get-ChildItem "$VsBt\VC\Tools\MSVC" -Directory | Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name
$MsvcRoot = "$VsBt\VC\Tools\MSVC\$MsvcVer"
$SdkRoot = "C:\Program Files (x86)\Windows Kits\10"
$SdkVer = Get-ChildItem "$SdkRoot\Include" -Directory | Where-Object { $_.Name -like "10.0.*" } | Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name

$CMakeBin = "$VsBt\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
$NinjaBin = "$VsBt\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"
$NinjaExe = Join-Path $NinjaBin "ninja.exe"
$CMakeExe = Join-Path $CMakeBin "cmake.exe"

$SdkBin = Join-Path "$SdkRoot\bin\$SdkVer\x64" ""
$env:INCLUDE = "$MsvcRoot\include;$SdkRoot\Include\$SdkVer\ucrt;$SdkRoot\Include\$SdkVer\shared;$SdkRoot\Include\$SdkVer\um;$SdkRoot\Include\$SdkVer\winrt"
$env:LIB = "$MsvcRoot\lib\x64;$SdkRoot\Lib\$SdkVer\ucrt\x64;$SdkRoot\Lib\$SdkVer\um\x64"
$env:PATH = "$MsvcRoot\bin\Hostx64\x64;$SdkBin;$CMakeBin;$NinjaBin;$env:PATH"
$env:BOOST_ROOT = "$Dir\third_party\boost_root"
$env:Boost_INCLUDE_DIR = "$Dir\third_party\boost_root"

$BuildDir = Join-Path $Dir "build"
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

$DirFwd = $Dir -replace '\\', '/'
$MsvcBin = ($MsvcRoot -replace '\\', '/') + "/bin/Hostx64/x64"
$SdkBinFwd = ($SdkRoot -replace '\\', '/') + "/bin/$SdkVer/x64"
$cmakeArgs = @(
    "-S", $DirFwd, "-B", ($BuildDir -replace '\\', '/'), "-G", "Ninja",
    "-DCMAKE_BUILD_TYPE=Release",
    "-DCMAKE_MAKE_PROGRAM=$NinjaExe",
    "-DCMAKE_C_COMPILER=$MsvcBin/cl.exe",
    "-DCMAKE_CXX_COMPILER=$MsvcBin/cl.exe",
    "-DCMAKE_ASM_COMPILER=$MsvcBin/ml64.exe",
    "-DCMAKE_RC_COMPILER=$SdkBinFwd/rc.exe",
    "-DCMAKE_MT=$SdkBinFwd/mt.exe",
    "-DCMAKE_AR=$MsvcBin/lib.exe",
    "-DCMAKE_LINKER=$MsvcBin/link.exe",
    "-DCMAKE_POLICY_DEFAULT_CMP194=NEW",
    "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
    "-DCMAKE_POLICY_DEFAULT_CMP0167=OLD"
) + @(
    "-DBOOST_ROOT=$DirFwd/third_party/boost_root",
    "-DBoost_INCLUDE_DIR=$DirFwd/third_party/boost_root",
    "-DBoost_NO_SYSTEM_PATHS=ON",
    "-DBoost_NO_BOOST_CMAKE=ON"
)

Write-Host "[a64_jit] MSVC $MsvcVer, SDK $SdkVer"
& $CMakeExe @cmakeArgs
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed with exit $LASTEXITCODE" }

& $CMakeExe --build $BuildDir --target a64_jit --parallel 6
if ($LASTEXITCODE -ne 0) { throw "Build failed with exit $LASTEXITCODE" }

$Dll = Join-Path $BuildDir "a64_jit.dll"
if (-not (Test-Path $Dll)) { throw "a64_jit.dll not produced" }
Copy-Item $Dll (Join-Path $Dir "a64_jit.dll") -Force
Write-Host "[a64_jit] Built $Dll -> $Dir\a64_jit.dll"
