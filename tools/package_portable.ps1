<#
.SYNOPSIS
    Packages a lean, self-contained portable Windows release of FBPG into dist/FBPG-Portable.zip.
.PARAMETER IncludeIcons
    Include legacy game-json/icons.png (~28.9 MB) inside the portable archive (default: $false).
    Icons are loaded locally from your Factorio install via sprite-manifest.json.
#>
param(
    [switch]$IncludeIcons = $false
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$rel  = Join-Path $root "build\Release"
$dist = Join-Path $root "dist\FBPG-Portable"
$zip  = Join-Path $root "dist\FBPG-Portable.zip"

$exe = Join-Path $rel "FactorioBlueprintGenerator.exe"
if (-not (Test-Path $exe)) {
    throw "Release executable not found at $exe. Build FactorioBlueprintGenerator (Release) first."
}

if (Test-Path $dist) { Remove-Item $dist -Recurse -Force }
if (Test-Path $zip)  { Remove-Item $zip -Force }
New-Item -ItemType Directory -Path $dist -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $dist "platforms") -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $dist "styles") -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $dist "game-json") -Force | Out-Null

# Core executable + lean Qt6 & C++ runtime DLLs
$coreFiles = @(
    "FactorioBlueprintGenerator.exe",
    "Qt6Core.dll",
    "Qt6Gui.dll",
    "Qt6Widgets.dll",
    "icuuc.dll",
    "vcruntime140.dll",
    "vcruntime140_1.dll",
    "msvcp140.dll",
    "msvcp140_1.dll",
    "msvcp140_2.dll",
    "concrt140.dll"
)
foreach ($f in $coreFiles) {
    $src = Join-Path $rel $f
    if (Test-Path $src) { Copy-Item $src $dist }
}

# Copy MSVC runtime from System32 if windeployqt did not deploy it
foreach ($rt in @("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll")) {
    if (-not (Test-Path (Join-Path $dist $rt))) {
        $sys = Join-Path $env:WINDIR "System32\$rt"
        if (Test-Path $sys) { Copy-Item $sys $dist }
    }
}

# Required Qt6 plugins
foreach ($sub in @("platforms\qwindows.dll", "styles\qmodernwindowsstyle.dll")) {
    $src = Join-Path $rel $sub
    if (Test-Path $src) { Copy-Item $src (Join-Path $dist $sub) }
}

# Game data
$dataFiles = @("data.json", "fluid-ports.json", "sprite-manifest.json")
if ($IncludeIcons) { $dataFiles += "icons.png" }
foreach ($df in $dataFiles) {
    $src = Join-Path $root "game-json\$df"
    if (Test-Path $src) { Copy-Item $src (Join-Path $dist "game-json\$df") }
}

# Portable quick-start & license notice
@"
FBPG — Factorio Blueprint Generator (Portable Windows x64)
==========================================================

Run FactorioBlueprintGenerator.exe directly from this folder.
All settings are stored locally in fbpg.ini (no Windows Registry writes).
Crash/hang diagnostics are written to crash.log next to the executable.

Optional environment variables:
  FBPG_DATA_DIR       Custom folder containing data.json / fluid-ports.json
  FBPG_FACTORIO_DATA  Path to Factorio/data for local Game sprites (G hotkey)
  FBPG_FACTORIO_MODS  Path to Factorio/mods for modded Game sprites

Third-party libraries:
  - Qt6 (Core, Gui, Widgets) dynamically linked under LGPLv3 (https://www.qt.io/licensing/)
  - nlohmann/json (MIT)
  - zlib (zlib license)
"@ | Set-Content -Path (Join-Path $dist "README.txt") -Encoding UTF8

Compress-Archive -Path "$dist\*" -DestinationPath $zip -CompressionLevel Optimal

$uncompMB = [math]::Round(((Get-ChildItem $dist -Recurse -File | Measure-Object -Property Length -Sum).Sum / 1MB), 2)
$zipMB    = [math]::Round(((Get-Item $zip).Length / 1MB), 2)
Write-Host "Packaged portable build:"
Write-Host "  Folder: $dist ($uncompMB MB uncompressed)"
Write-Host "  Zip:    $zip ($zipMB MB)"
