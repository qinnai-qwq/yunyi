<#
.SYNOPSIS
    Build and run the end-to-end smoke test.

.DESCRIPTION
    Spawns a fake Minecraft echo server, a real relay and a real host agent,
    creates a room over HTTP, then pushes payloads through a raw TCP player
    connection and compares the echo byte for byte.

    Expects tools\build.ps1 to have produced x64\<Configuration>.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File tools\run_smoke.ps1
    powershell -ExecutionPolicy Bypass -File tools\run_smoke.ps1 -Full
#>
param(
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',

    [switch]$Full
)

$ErrorActionPreference = 'Stop'

$root     = Split-Path -Parent $PSScriptRoot
$smokeDir = Join-Path $PSScriptRoot 'smoke'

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

$exe = Get-ChildItem -Path (Join-Path $root "x64\$Configuration") -Filter '*.exe' -File `
       -ErrorAction SilentlyContinue |
       Where-Object { $_.BaseName -notlike '*GUI' } |
       Select-Object -First 1
if (-not $exe) {
    throw "Relay executable not found in x64\$Configuration - run tools\build.ps1 first"
}

$msbuild = Find-MSBuild
$smokeProj = Join-Path $smokeDir 'smoke.vcxproj'
Write-Host "=== Building smoke harness ==="
& $msbuild $smokeProj -t:Rebuild -p:Configuration=$Configuration -p:Platform=x64 -m -v:minimal /nologo
if ($LASTEXITCODE -ne 0) { throw 'smoke.vcxproj build failed' }

$smokeExe = Join-Path $smokeDir "x64\$Configuration\smoke.exe"
$outDir   = Join-Path $smokeDir 'out'
if (Test-Path $outDir) { Remove-Item $outDir -Recurse -Force }

$smokeArgs = @('--exe', $exe.FullName, '--workdir', $outDir)
if ($Full) { $smokeArgs += '--full' }

Write-Host "=== Running smoke test ==="
& $smokeExe @smokeArgs
$code = $LASTEXITCODE

exit $code
