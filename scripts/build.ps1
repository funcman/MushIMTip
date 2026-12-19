#=====================================================================
# build.ps1 - MushIMTip one-click build script (PowerShell)
#
# Usage:
#   scripts\build.ps1               # Release build
#   scripts\build.ps1 -Config Debug # Debug build
#   scripts\build.ps1 -Clean        # Clean and rebuild (can combine with -Config)
#   scripts\build.ps1 -CleanOnly    # Clean only, do not build
#
# Outputs:
#   bin\<Config>\MushIMTip.exe
#=====================================================================
param(
    [ValidateSet("Debug", "Release")]
    [string]$Config = "Release",
    [string]$Arch = "x64",
    [switch]$Clean,
    [switch]$CleanOnly
)

$ErrorActionPreference = "Stop"

$Root  = Split-Path -Parent $PSScriptRoot
$Build = Join-Path $Root "build"

#--- Clean: build/ and the build artifacts under bin/ -------------------
function Invoke-Clean {
    Write-Host "==> Cleaning build artifacts ..."
    Remove-Item -Recurse -Force $Build -ErrorAction SilentlyContinue
    Remove-Item -Recurse -Force (Join-Path $Root "bin") -ErrorAction SilentlyContinue
}

if ($Clean -or $CleanOnly) {
    Invoke-Clean
    if ($CleanOnly) { exit 0 }
}

#--- Pick the newest Visual Studio instance the Installer reports complete ---
# CMake's Visual Studio generators refuse instances the Visual Studio
# Installer does not report as complete (e.g. an update pending a reboot);
# the install directory alone is not enough. So filter on isComplete and
# pick the newest candidate that actually contains a C++ toolset.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsInstance = $null

if (Test-Path $vswhere) {
    $instances = @()
    try {
        # Join lines first: feeding vswhere's multi-line JSON to ConvertFrom-Json
        # line by line mis-parses (each instance ends up with array properties).
        $json = (& $vswhere -all -products * -format json) -join "`n"
        # PS 5.1 emits the parsed array as ONE pipeline item, so capture it into
        # a variable first; @() then yields the instances, not a nested array.
        $parsed = $json | ConvertFrom-Json
        $instances = @($parsed)
    } catch { $instances = @() }

    $candidates = @($instances |
        Where-Object { $_.isComplete -and $_.installationPath } |
        Sort-Object { try { [version]$_.installationVersion } catch { [version]"0.0" } } -Descending)

    foreach ($inst in $candidates) {
        if (Test-Path (Join-Path $inst.installationPath "VC\Tools\MSVC")) {
            $vsInstance = $inst
            break
        }
    }
}

if (-not $vsInstance) {
    if (-not (Test-Path $vswhere)) {
        Write-Error "Visual Studio not found (${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe missing); install Visual Studio with the C++ workload."
    }
    Write-Error ("No usable Visual Studio instance: vswhere reports no complete instance with a C++ toolset (VC\Tools\MSVC). " +
        "Instances with a pending update or reboot are unusable; complete or repair them in the Visual Studio Installer, then rebuild.")
}

$major = ([version]$vsInstance.installationVersion).Major
$generator = switch ($major) {
    18 { "Visual Studio 18 2026" }
    17 { "Visual Studio 17 2022" }
    16 { "Visual Studio 16 2019" }
    default { $null }
}

if (-not $generator) {
    Write-Error "Visual Studio $major ($($vsInstance.installationVersion)) has no matching CMake generator."
}

Write-Host "==> VS: $($vsInstance.installationPath) ($($vsInstance.installationVersion))"

#--- Find cmake: prefer PATH, then the one bundled with Visual Studio -------
$cmake = $null

$cmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
if ($cmd) {
    $cmake = $cmd.Source
} else {
    $candidate = Join-Path $vsInstance.installationPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    if (Test-Path $candidate) { $cmake = $candidate }
}

if (-not $cmake) {
    Write-Error "cmake not found; please install CMake or Visual Studio"
}

Write-Host "==> cmake: $cmake"

#--- Wipe the build directory if the cached generator/instance changed ------
# Reusing a cache configured for another generator or another VS instance
# makes CMake fail with a CMAKE_GENERATOR(_INSTANCE) mismatch.
$cacheFile = Join-Path $Build "CMakeCache.txt"
if (Test-Path $cacheFile) {
    function Get-CacheValue([string]$name) {
        $prefix = $name + ":"
        foreach ($line in Get-Content $cacheFile) {
            if (-not $line.StartsWith($prefix)) { continue }
            $idx = $line.IndexOf("=")
            if ($idx -ge 0) { return $line.Substring($idx + 1) }
        }
    }

    $cacheGen  = Get-CacheValue "CMAKE_GENERATOR"
    $cacheInst = Get-CacheValue "CMAKE_GENERATOR_INSTANCE"

    # CMakeCache stores paths with forward slashes; normalize both sides.
    $instPath  = $vsInstance.installationPath.Replace('/', '\').TrimEnd('\').ToLower()
    if ($cacheInst) { $cacheInst = $cacheInst.Replace('/', '\').TrimEnd('\').ToLower() }

    if ((-not $cacheGen) -or ($cacheGen -ne $generator) -or ($cacheInst -and $cacheInst -ne $instPath)) {
        Write-Host "==> Cached generator [$cacheGen / $cacheInst] differs from selected [$generator / $instPath]; wiping build/ ..."
        Remove-Item -Recurse -Force $Build
    }
}

#--- Configure ---------------------------------------------------------------
Write-Host "==> Configuring ($Config / $Arch) with $generator ..."
& $cmake -G $generator -S $Root -B $Build -A $Arch
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "==> Building ..."
# /nr:false keeps MSBuild from spawning reusable worker nodes, which fails
# silently in restricted/sandboxed environments.
& $cmake --build $Build --config $Config --parallel -- /nr:false
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host ""
Write-Host "==> Build complete"
Write-Host "    Executable: $Root\bin\$Config\MushIMTip.exe"
