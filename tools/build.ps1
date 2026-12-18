<#
.SYNOPSIS
    Build every product project (Engine / relay / GUI).

.DESCRIPTION
    Rebuilds all *.vcxproj files sitting in the repo root with MSBuild.
    tools\smoke lives in a subdirectory and is therefore not touched here.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File tools\build.ps1
    powershell -ExecutionPolicy Bypass -File tools\build.ps1 -Configuration Debug
#>
param(
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',

    [ValidateSet('x64')]
    [string]$Platform = 'x64'
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot

function Find-MSBuild {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -requires Microsoft.Component.MSBuild `
            -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
        if ($found) { return $found }
    }
    $fallback = 'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe'
    if (Test-Path $fallback) { return $fallback }
    throw 'MSBuild.exe not found (install the MSVC build tools or edit Find-MSBuild)'
}

$msbuild = Find-MSBuild
Write-Host "MSBuild : $msbuild"
Write-Host "Target  : $Configuration|$Platform"

$projects = Get-ChildItem -Path $root -Filter '*.vcxproj' -File | Sort-Object Name
if (-not $projects) { throw "No .vcxproj found in $root" }

foreach ($proj in $projects) {
    Write-Host "=== $($proj.Name) ==="
    # No -m: multiproc mode deadlocks on the GUI project on this machine.
    # Single-node is a bit slower but reliable; cl parallelism is unaffected.
    & $msbuild $proj.FullName -t:Rebuild -p:Configuration=$Configuration -p:Platform=$Platform -v:minimal /nologo -nodeReuse:false
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed: $($proj.Name)"
    }
}

$outDir = Join-Path $root "$Platform\$Configuration"
Write-Host "Build OK -> $outDir"
