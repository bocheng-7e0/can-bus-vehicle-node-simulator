#requires -Version 5.1
<#
.SYNOPSIS
Configure and build the Bootloader with one of the project CMake presets.

.DESCRIPTION
The build directory contains generated files with absolute paths. If the
project is moved, those files describe the old location and CMake refuses to
reuse them. This script detects that case and removes only the generated
build\<Preset> directory before configuring and building again.
#>
[CmdletBinding()]
param(
    [ValidateSet('Debug', 'Release')]
    [string]$Preset = 'Debug',

    [switch]$Clean
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$bootloaderDir = $PSScriptRoot
$presetsFile = Join-Path $bootloaderDir 'CMakePresets.json'
if (-not (Test-Path -LiteralPath $presetsFile -PathType Leaf)) {
    throw "CMakePresets.json was not found next to build.ps1 ($bootloaderDir)."
}

$cmakeCommand = Get-Command -Name 'cmake' -CommandType Application -ErrorAction SilentlyContinue |
    Select-Object -First 1
if ($null -eq $cmakeCommand) {
    throw 'cmake was not found on PATH. Make sure `cmake --version` works in this terminal.'
}
$cmake = $cmakeCommand.Source

$buildDir = Join-Path (Join-Path $bootloaderDir 'build') $Preset
$cacheFile = Join-Path $buildDir 'CMakeCache.txt'

function ConvertTo-NormalizedPath {
    param([Parameter(Mandatory = $true)][string]$Path)
    $full = [System.IO.Path]::GetFullPath($Path)
    return $full.Replace('/', '\').TrimEnd('\').ToLowerInvariant()
}

$expectedSource = ConvertTo-NormalizedPath $bootloaderDir
$expectedBuild = ConvertTo-NormalizedPath $buildDir
$resetReason = $null

if ($Clean) {
    $resetReason = 'Clean was requested'
}
elseif (Test-Path -LiteralPath $cacheFile -PathType Leaf) {
    $cacheText = Get-Content -LiteralPath $cacheFile -Raw -Encoding UTF8
    $sourceMatch = [regex]::Match($cacheText, '(?m)^CMAKE_HOME_DIRECTORY:INTERNAL=(.+?)\r?$')
    $buildMatch = [regex]::Match($cacheText, '(?m)^CMAKE_CACHEFILE_DIR:INTERNAL=(.+?)\r?$')
    $cachedSource = $null
    $cachedBuild = $null
    if ($sourceMatch.Success -and $buildMatch.Success) {
        try {
            $cachedSource = ConvertTo-NormalizedPath $sourceMatch.Groups[1].Value
            $cachedBuild = ConvertTo-NormalizedPath $buildMatch.Groups[1].Value
        }
        catch {
            # An unreadable path is handled in the same way as a stale cache.
        }
    }

    if ($null -eq $cachedSource -or $null -eq $cachedBuild) {
        $resetReason = 'CMakeCache.txt does not contain usable source/build paths'
    }
    elseif ($cachedSource -ne $expectedSource -or $cachedBuild -ne $expectedBuild) {
        $resetReason = "CMakeCache.txt was generated for $($sourceMatch.Groups[1].Value)"
    }
}
elseif (Test-Path -LiteralPath $buildDir) {
    $resetReason = 'the build directory exists without CMakeCache.txt'
}

if ($null -ne $resetReason) {
    if (Test-Path -LiteralPath $buildDir) {
        Write-Host "[build] Resetting generated directory: $buildDir"
        Write-Host "[build] Reason: $resetReason"
        Remove-Item -LiteralPath $buildDir -Recurse -Force
    }
    else {
        Write-Host "[build] No generated directory to reset for preset '$Preset'."
    }
}

Write-Host "[build] Configuring preset '$Preset'..."
& $cmake --preset $Preset
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

Write-Host "[build] Building preset '$Preset'..."
& $cmake --build --preset $Preset
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

exit 0
