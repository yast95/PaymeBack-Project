#requires -Version 5.1
<#
.SYNOPSIS
Extracts a local title package into the ignored extracted/ workspace and
generates the deps-driven analysis inputs.

.DESCRIPTION
Steps:
  1. Verifies the SHA-256 of -XapkPath. The expected hash is taken from
     -ExpectedSha256, or from analysis/input.sha256 when -ExpectedSha256 is
     omitted. On success the verified hash is recorded in analysis/input.sha256.
  2. Unpacks the outer archive into extracted/xapk/ using zip-slip checks.
  3. Reads every nested *.apk and extracts:
       lib/arm64-v8a/*.so -> extracted/arm64/lib/arm64-v8a/
       assets/*           -> extracted/assets/
  4. Writes sorted asset paths to analysis/assets.txt.
  5. Runs llvm-readelf -d and llvm-readelf --dyn-syms on every local arm64
     library and writes analysis/deps.txt. Source library names are replaced
     with ordinal labels (lib-01, lib-02, ...) so the analysis files do not
     embed title-identifying filenames.

.PARAMETER XapkPath
Path to the local .xapk package.

.PARAMETER ExpectedSha256
Optional expected SHA-256 (64 hex characters). When omitted, the hash from
analysis/input.sha256 is used if that file exists.

.PARAMETER ReadelfPath
Optional explicit path to llvm-readelf.exe. Otherwise LLVM_READELF, PATH,
ANDROID_NDK_HOME / ANDROID_NDK_ROOT / ANDROID_HOME NDK folders, and common
LLVM install locations are searched.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$XapkPath,

    [string]$ExpectedSha256 = '',

    [string]$ReadelfPath = ''
)

Set-StrictMode -Version 2.0
$ErrorActionPreference = 'Stop'

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$ExtractedRoot = Join-Path $ProjectRoot 'extracted'
$XapkOutput = Join-Path $ExtractedRoot 'xapk'
$Arm64Output = Join-Path $ExtractedRoot 'arm64\lib\arm64-v8a'
$AssetsOutput = Join-Path $ExtractedRoot 'assets'
$AnalysisDir = Join-Path $ProjectRoot 'analysis'
$HashFile = Join-Path $AnalysisDir 'input.sha256'
$DepsFile = Join-Path $AnalysisDir 'deps.txt'
$AssetsFile = Join-Path $AnalysisDir 'assets.txt'

function Write-Utf8NoBom {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][AllowEmptyString()][string[]]$Lines
    )
    $encoding = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllLines($Path, $Lines, $encoding)
}

function Test-SafeRelativePath {
    param([Parameter(Mandatory = $true)][string]$RelativePath)
    if ([string]::IsNullOrWhiteSpace($RelativePath)) { return $false }
    if ($RelativePath.StartsWith('/') -or $RelativePath.StartsWith('\')) { return $false }
    if ($RelativePath -match '^[A-Za-z]:') { return $false }
    if ($RelativePath.Contains(':')) { return $false }
    $parts = $RelativePath -split '[\\/]'
    foreach ($part in $parts) {
        if ($part -eq '..') { return $false }
    }
    return $true
}

function Copy-EntryToFile {
    param(
        [Parameter(Mandatory = $true)][System.IO.Compression.ZipArchiveEntry]$Entry,
        [Parameter(Mandatory = $true)][string]$DestinationFile
    )
    $parent = Split-Path -Parent $DestinationFile
    if (-not [System.IO.Directory]::Exists($parent)) {
        [System.IO.Directory]::CreateDirectory($parent) | Out-Null
    }
    $inputStream = $Entry.Open()
    try {
        $outputStream = [System.IO.File]::Open(
            $DestinationFile,
            [System.IO.FileMode]::Create,
            [System.IO.FileAccess]::Write,
            [System.IO.FileShare]::None)
        try {
            $inputStream.CopyTo($outputStream)
        } finally {
            $outputStream.Dispose()
        }
    } finally {
        $inputStream.Dispose()
    }
}

function Expand-ZipSafe {
    param(
        [Parameter(Mandatory = $true)][string]$ArchivePath,
        [Parameter(Mandatory = $true)][string]$DestinationDirectory
    )
    $destinationFull = [System.IO.Path]::GetFullPath($DestinationDirectory)
    if (-not $destinationFull.EndsWith([System.IO.Path]::DirectorySeparatorChar)) {
        $destinationFull += [System.IO.Path]::DirectorySeparatorChar
    }
    if (-not [System.IO.Directory]::Exists($destinationFull)) {
        [System.IO.Directory]::CreateDirectory($destinationFull) | Out-Null
    }

    $archive = [System.IO.Compression.ZipFile]::OpenRead($ArchivePath)
    try {
        foreach ($entry in $archive.Entries) {
            $rawName = $entry.FullName
            $isDirectory = $rawName.EndsWith('/') -or $rawName.EndsWith('\')
            $relative = $rawName.Replace('\', '/').TrimStart('/')
            if (-not (Test-SafeRelativePath -RelativePath $relative)) {
                throw "Unsafe archive entry path rejected: '$rawName'"
            }
            $relativePlatform = $relative.Replace('/', [System.IO.Path]::DirectorySeparatorChar)
            $target = [System.IO.Path]::GetFullPath((Join-Path $destinationFull $relativePlatform))
            if (-not $target.StartsWith($destinationFull, [System.StringComparison]::OrdinalIgnoreCase)) {
                throw "Archive entry escapes destination: '$rawName'"
            }
            if ($isDirectory) {
                if (-not [System.IO.Directory]::Exists($target)) {
                    [System.IO.Directory]::CreateDirectory($target) | Out-Null
                }
                continue
            }
            [System.IO.Directory]::CreateDirectory((Split-Path -Parent $target)) | Out-Null
            Copy-EntryToFile -Entry $entry -DestinationFile $target
        }
    } finally {
        $archive.Dispose()
    }
}

function Resolve-Readelf {
    param([string]$ExplicitPath)
    $candidates = New-Object System.Collections.Generic.List[string]

    if (-not [string]::IsNullOrWhiteSpace($ExplicitPath)) {
        $candidates.Add($ExplicitPath)
    }
    if (-not [string]::IsNullOrWhiteSpace($env:LLVM_READELF)) {
        $candidates.Add($env:LLVM_READELF)
    }
    $onPath = Get-Command 'llvm-readelf' -ErrorAction SilentlyContinue
    if ($onPath -ne $null -and -not [string]::IsNullOrWhiteSpace($onPath.Source)) {
        $candidates.Add($onPath.Source)
    }
    $ndkRoots = @()
    if (-not [string]::IsNullOrWhiteSpace($env:ANDROID_NDK_HOME)) { $ndkRoots += $env:ANDROID_NDK_HOME }
    if (-not [string]::IsNullOrWhiteSpace($env:ANDROID_NDK_ROOT)) { $ndkRoots += $env:ANDROID_NDK_ROOT }
    $sdkRoots = @()
    if (-not [string]::IsNullOrWhiteSpace($env:ANDROID_HOME)) { $sdkRoots += $env:ANDROID_HOME }
    if (-not [string]::IsNullOrWhiteSpace($env:ANDROID_SDK_ROOT)) { $sdkRoots += $env:ANDROID_SDK_ROOT }
    if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        $sdkRoots += (Join-Path $env:LOCALAPPDATA 'Android\Sdk')
    }
    foreach ($sdk in $sdkRoots) {
        $ndkDir = Join-Path $sdk 'ndk'
        if (Test-Path -LiteralPath $ndkDir) {
            Get-ChildItem -LiteralPath $ndkDir -Directory -ErrorAction SilentlyContinue | ForEach-Object {
                $candidates.Add((Join-Path $_.FullName 'toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-readelf.exe'))
            }
        }
    }
    foreach ($ndk in $ndkRoots) {
        $candidates.Add((Join-Path $ndk 'toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-readelf.exe'))
    }
    $llvmDirs = @(
        'C:\Program Files\LLVM\bin',
        'C:\Program Files (x86)\LLVM\bin'
    )
    if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        $llvmDirs += (Join-Path $env:LOCALAPPDATA 'Programs\LLVM\bin')
    }
    foreach ($dir in $llvmDirs) {
        $candidates.Add((Join-Path $dir 'llvm-readelf.exe'))
    }

    foreach ($candidate in $candidates) {
        if ([string]::IsNullOrWhiteSpace($candidate)) { continue }
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return (Resolve-Path -LiteralPath $candidate).Path
        }
    }
    throw ('llvm-readelf.exe was not found. Pass -ReadelfPath <path>, set LLVM_READELF, ' +
           'install the Android NDK, or install LLVM and make llvm-readelf available on PATH.')
}

# ---------------------------------------------------------------------------
# 1. Input and SHA-256 verification
# ---------------------------------------------------------------------------
if (-not (Test-Path -LiteralPath $XapkPath -PathType Leaf)) {
    throw "Input package not found: '$XapkPath'"
}
$resolvedInput = (Resolve-Path -LiteralPath $XapkPath).Path
$actualHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $resolvedInput).Hash.ToUpperInvariant()

if (-not [System.IO.Directory]::Exists($AnalysisDir)) {
    [System.IO.Directory]::CreateDirectory($AnalysisDir) | Out-Null
}

$expectedNormalized = ''
if (-not [string]::IsNullOrWhiteSpace($ExpectedSha256)) {
    $expectedNormalized = $ExpectedSha256.Trim().ToUpperInvariant()
} elseif (Test-Path -LiteralPath $HashFile -PathType Leaf) {
    $recorded = Get-Content -LiteralPath $HashFile -ErrorAction Stop | Select-Object -First 1
    if ($recorded -ne $null) {
        $token = ($recorded.Trim() -split '\s+')[0]
        if ($token -match '^[0-9A-Fa-f]{64}$') {
            $expectedNormalized = $token.ToUpperInvariant()
        }
    }
}

if (-not [string]::IsNullOrWhiteSpace($expectedNormalized)) {
    if ($expectedNormalized -notmatch '^[0-9A-F]{64}$') {
        throw "Expected SHA-256 must be 64 hexadecimal characters: '$expectedNormalized'"
    }
    if ($actualHash -ne $expectedNormalized) {
        throw "SHA-256 mismatch: expected $expectedNormalized but got $actualHash"
    }
    Write-Host "SHA-256 verified: $actualHash"
} else {
    Write-Host "SHA-256 computed and recorded (no expected hash supplied): $actualHash"
}

Write-Utf8NoBom -Path $HashFile -Lines @($actualHash)

# Resolve the tool before doing the heavy extraction so failures are immediate.
$readelf = Resolve-Readelf -ExplicitPath $ReadelfPath

# ---------------------------------------------------------------------------
# 2. Fresh ignored extraction directories
# ---------------------------------------------------------------------------
foreach ($dir in @($XapkOutput, $Arm64Output, $AssetsOutput)) {
    if (Test-Path -LiteralPath $dir) {
        Remove-Item -LiteralPath $dir -Recurse -Force
    }
    [System.IO.Directory]::CreateDirectory($dir) | Out-Null
}

# ---------------------------------------------------------------------------
# 3. Unpack outer XAPK and nested split APKs
# ---------------------------------------------------------------------------
Expand-ZipSafe -ArchivePath $resolvedInput -DestinationDirectory $XapkOutput

$assetSet = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::Ordinal)
$assetEntries = New-Object System.Collections.Generic.List[string]
$soCount = 0

$nestedApks = Get-ChildItem -LiteralPath $XapkOutput -Filter '*.apk' -File | Sort-Object Name
foreach ($apk in $nestedApks) {
    $apkZip = [System.IO.Compression.ZipFile]::OpenRead($apk.FullName)
    try {
        foreach ($entry in $apkZip.Entries) {
            $entryName = $entry.FullName.Replace('\', '/')
            if ($entryName.EndsWith('/')) { continue }

            if ($entryName.StartsWith('lib/arm64-v8a/') -and $entryName.EndsWith('.so')) {
                $leaf = [System.IO.Path]::GetFileName($entryName)
                if ([string]::IsNullOrWhiteSpace($leaf) -or $leaf -ne [System.IO.Path]::GetFileName($leaf)) {
                    throw "Unsafe native library entry rejected: '$entryName'"
                }
                $target = Join-Path $Arm64Output $leaf
                Copy-EntryToFile -Entry $entry -DestinationFile $target
                $soCount += 1
                continue
            }

            if ($entryName.StartsWith('assets/')) {
                $relativeAsset = $entryName.Substring('assets/'.Length)
                if (-not (Test-SafeRelativePath -RelativePath $relativeAsset)) {
                    throw "Unsafe asset entry rejected: '$entryName'"
                }
                if ($assetSet.Add($relativeAsset)) {
                    $platformRelative = $relativeAsset.Replace('/', [System.IO.Path]::DirectorySeparatorChar)
                    $target = [System.IO.Path]::GetFullPath((Join-Path $AssetsOutput $platformRelative))
                    $assetsFull = [System.IO.Path]::GetFullPath($AssetsOutput)
                    if (-not $assetsFull.EndsWith([System.IO.Path]::DirectorySeparatorChar)) {
                        $assetsFull += [System.IO.Path]::DirectorySeparatorChar
                    }
                    if (-not $target.StartsWith($assetsFull, [System.StringComparison]::OrdinalIgnoreCase)) {
                        throw "Asset entry escapes assets directory: '$entryName'"
                    }
                    Copy-EntryToFile -Entry $entry -DestinationFile $target
                    $assetEntries.Add($relativeAsset)
                }
            }
        }
    } finally {
        $apkZip.Dispose()
    }
}

if ($soCount -eq 0) {
    throw 'No lib/arm64-v8a/*.so entries were found in the nested APKs.'
}
if ($assetEntries.Count -eq 0) {
    throw 'No assets/* entries were found in the nested APKs.'
}

$sortedAssets = $assetEntries.ToArray()
[System.Array]::Sort($sortedAssets, [System.StringComparer]::Ordinal)
Write-Utf8NoBom -Path $AssetsFile -Lines $sortedAssets
Write-Host "Extracted $soCount arm64-v8a libraries and $($sortedAssets.Length) assets."

# ---------------------------------------------------------------------------
# 4. Dependency analysis with llvm-readelf into analysis/deps.txt
# ---------------------------------------------------------------------------
$libraryFiles = Get-ChildItem -LiteralPath $Arm64Output -Filter '*.so' -File | Sort-Object Name
$depsLines = New-Object System.Collections.Generic.List[string]
$depsLines.Add('# paymeback dependency analysis')
$depsLines.Add('# format: 1')
$depsLines.Add('# input-sha256: ' + $actualHash)
$depsLines.Add('# tool: llvm-readelf (-d and --wide --dyn-syms)')
$depsLines.Add('# note: source library names are replaced with ordinal labels')
$depsLines.Add('# note: only NEEDED entries and UND dynsym rows are retained')
$depsLines.Add('# libraries: ' + $libraryFiles.Count)

$ordinal = 0
foreach ($library in $libraryFiles) {
    $ordinal += 1
    $label = 'lib-{0:D2}' -f $ordinal
    $libraryHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $library.FullName).Hash.ToLowerInvariant()

    $dynamicLines = @(& $readelf -d $library.FullName 2>&1)
    if ($LASTEXITCODE -ne 0) {
        throw "llvm-readelf -d failed for library #$ordinal (exit $LASTEXITCODE)"
    }
    $symbolLines = @(& $readelf --wide --dyn-syms $library.FullName 2>&1)
    if ($LASTEXITCODE -ne 0) {
        throw "llvm-readelf --dyn-syms failed for library #$ordinal (exit $LASTEXITCODE)"
    }

    $depsLines.Add("[LIBRARY $label] sha256=$libraryHash")
    $depsLines.Add('--- NEEDED ---')
    foreach ($line in $dynamicLines) {
        if (([string]$line) -match '\(NEEDED\)') {
            $depsLines.Add([string]$line)
        }
    }
    $depsLines.Add('--- UND ---')
    foreach ($line in $symbolLines) {
        if (([string]$line) -match '^\s*\d+:\s+\S+\s+\S+\s+\S+\s+\S+\s+\S+\s+UND\s+\S+') {
            $depsLines.Add([string]$line)
        }
    }
    $depsLines.Add("[/LIBRARY $label]")
}

Write-Utf8NoBom -Path $DepsFile -Lines $depsLines.ToArray()
Write-Host "Wrote dependency analysis: $DepsFile"
Write-Host "Wrote asset inventory: $AssetsFile"
