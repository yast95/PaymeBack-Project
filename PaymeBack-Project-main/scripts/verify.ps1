<#
.SYNOPSIS
    One-shot verification for PaymeBack-Project.

.DESCRIPTION
    Runs every check the repository can run without a local copy of the title:
      1. byte-compiles the Python sources
      2. reports Vulkan bridge coverage against analysis/deps.txt
      3. runs the native aarch64 import-stub self-test (Unicorn, quick mode)
      4. runs the differential stub fuzz harness (quick sweep)
      5. configures, builds and tests the C harness (Windows x64 only)

    Exits non-zero on the first failure. Nothing under extracted/ is read.

.PARAMETER Python
    Python interpreter to use. Defaults to "python" on PATH.

.PARAMETER BuildDir
    CMake build directory. Defaults to build/verify.

.PARAMETER SkipC
    Skip the C harness build and tests (useful on non-Windows hosts).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\verify.ps1
#>
param(
    [string]$Python = "python",
    [string]$BuildDir = "build/verify",
    [switch]$SkipC
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    Write-Host "== 1/5 Python byte-compile ==" -ForegroundColor Cyan
    & $Python -m compileall -q runtime tools
    if ($LASTEXITCODE -ne 0) { throw "compileall failed" }

    Write-Host "== 2/5 Vulkan bridge coverage ==" -ForegroundColor Cyan
    & $Python tools\vk_coverage.py --check
    if ($LASTEXITCODE -ne 0) { throw "vk_coverage failed" }

    Write-Host "== 3/5 Native aarch64 stubs selftest ==" -ForegroundColor Cyan
    $prevQuick = $env:NATIVE_STUBS_QUICK
    $env:NATIVE_STUBS_QUICK = "1"
    try {
        & $Python tools\native_stubs_selftest.py
        if ($LASTEXITCODE -ne 0) { throw "native_stubs_selftest failed" }
    } finally {
        if ($null -eq $prevQuick) { Remove-Item Env:NATIVE_STUBS_QUICK -ErrorAction SilentlyContinue }
        else { $env:NATIVE_STUBS_QUICK = $prevQuick }
    }

    Write-Host "== 4/5 Native stub differential fuzz ==" -ForegroundColor Cyan
    & $Python tools\stub_fuzz.py 40
    if ($LASTEXITCODE -ne 0) { throw "stub_fuzz failed" }

    if ($SkipC) {
        Write-Host "== 5/5 C harness skipped (-SkipC) ==" -ForegroundColor Yellow
        return
    }

    Write-Host "== 5/5 C harness build and tests ==" -ForegroundColor Cyan
    $cmake = Get-Command cmake -ErrorAction SilentlyContinue
    if (-not $cmake) {
        $candidates = @(
            "${env:ProgramFiles}\CMake\bin\cmake.exe",
            "${env:ProgramFiles(x86)}\CMake\bin\cmake.exe",
            "${env:ProgramFiles(x86)}\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe",
            "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        )
        $cmake = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
        if (-not $cmake) { throw "cmake not found on PATH or in the usual Visual Studio locations" }
    } else {
        $cmake = $cmake.Source
    }
    $ctest = Join-Path (Split-Path -Parent $cmake) "ctest.exe"

    & $cmake -S . -B $BuildDir -A x64
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }

    & $cmake --build $BuildDir --config Release
    if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }

    & $ctest --test-dir $BuildDir -C Release --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw "ctest failed" }

    Write-Host "== all checks passed ==" -ForegroundColor Green
}
finally {
    Pop-Location
}
