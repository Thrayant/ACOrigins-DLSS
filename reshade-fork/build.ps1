<#
.SYNOPSIS
  Clones, pins, patches and builds our minimal-GUI ReShade fork.

.DESCRIPTION
  Produces external\reshade-src\bin\x64\Release\ReShade64.dll, which ships as dxgi.dll.
  See reshade-fork\README.md for the upstream pin and the invariants this build must preserve.

.EXAMPLE
  .\build.ps1
  .\build.ps1 -Clean
#>

[CmdletBinding()]
param(
    # Discard local changes in the clone and re-apply the patch from scratch.
    [switch] $Clean
)

$ErrorActionPreference = 'Stop'

$RepoRoot  = Split-Path -Parent $PSScriptRoot
$SrcDir    = Join-Path $RepoRoot 'external\reshade-src'
$PatchDir  = Join-Path $PSScriptRoot 'patches'
$VenvDir   = Join-Path $SrcDir '.build-venv'
$MSBuild   = 'C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe'

# Must match reshade-fork\README.md and the API version of external\reshade\include.
$UpstreamTag = 'v6.8.0'
$UpstreamUrl = 'https://github.com/crosire/reshade'

function Write-Head([string] $text) {
    Write-Host ''
    Write-Host $text -ForegroundColor Cyan
    Write-Host ('-' * $text.Length) -ForegroundColor DarkGray
}

if (-not (Test-Path -LiteralPath $MSBuild)) {
    throw "MSBuild not found at '$MSBuild'."
}

# --- clone and pin -----------------------------------------------------------------------------

if (-not (Test-Path -LiteralPath (Join-Path $SrcDir '.git'))) {
    Write-Head "Cloning $UpstreamUrl"
    git clone --recurse-submodules --shallow-submodules $UpstreamUrl $SrcDir
}

Push-Location $SrcDir
try {
    if ($Clean) {
        Write-Head "Discarding local changes"
        git checkout -- .
    }

    $describe = (git describe --tags --exact-match 2>$null)
    if ($describe -ne $UpstreamTag) {
        Write-Head "Pinning to $UpstreamTag"
        git fetch --tags
        git checkout -q $UpstreamTag
        git submodule update --init --recursive --depth 1
    }

    # --- patch ---------------------------------------------------------------------------------

    Write-Head "Applying patches"
    foreach ($patch in (Get-ChildItem -LiteralPath $PatchDir -Filter '*.patch' | Sort-Object Name)) {
        # Already applied is the normal case on a re-run, not a failure.
        & git apply --reverse --check $patch.FullName 2>$null
        if ($LASTEXITCODE -eq 0) {
            Write-Host "    already applied: $($patch.Name)" -ForegroundColor DarkGray
            continue
        }

        & git apply --check $patch.FullName
        if ($LASTEXITCODE -ne 0) {
            throw "Patch does not apply cleanly: $($patch.Name). Re-run with -Clean, or re-cut the patch against $UpstreamTag."
        }

        git apply $patch.FullName
        Write-Host "    applied: $($patch.Name)" -ForegroundColor Green
    }

    # Guard invariant 1. A fork that cannot load RenoDX has no reason to exist.
    $projectText = Get-Content -LiteralPath 'ReShade.vcxproj' -Raw
    if ($projectText -notmatch 'RESHADE_ADDON=2;RESHADE_MINIMAL_GUI=1') {
        throw "ReShade.vcxproj does not carry RESHADE_ADDON=2 with RESHADE_MINIMAL_GUI=1 - refusing to build (architecture 1a, invariant 1)."
    }
}
finally {
    Pop-Location
}

# --- python for glad's codegen -----------------------------------------------------------------

# A venv records the interpreter it was created from (pyvenv.cfg 'home'). After a Python reinstall
# that path is gone and every venv command dies with "No Python at ...", so rebuild it instead.
$venvCfg = Join-Path $VenvDir 'pyvenv.cfg'
if (Test-Path -LiteralPath $venvCfg) {
    $venvHome = (Get-Content -LiteralPath $venvCfg | Where-Object { $_ -match '^home\s*=' } | Select-Object -First 1) -replace '^home\s*=\s*', ''
    if ($venvHome -and -not (Test-Path -LiteralPath $venvHome)) {
        Write-Head "Rebuilding build virtualenv (its Python at '$venvHome' is gone)"
        Remove-Item -LiteralPath $VenvDir -Recurse -Force
    }
}
if (-not (Test-Path -LiteralPath (Join-Path $VenvDir 'Scripts\pip.exe'))) {
    Write-Head "Creating build virtualenv"

    # The 'python' on PATH is usually the Microsoft Store stub, which is not a Python at all.
    $python = (& py -0p 2>$null | Select-String -Pattern '^\s*-V:3\.\d+\s+\*?\s*(.+python\.exe)' |
               ForEach-Object { $_.Matches[0].Groups[1].Value.Trim() } | Select-Object -First 1)
    if (-not $python) { $python = (Get-Command python -ErrorAction SilentlyContinue).Source }
    if (-not $python) { throw "No usable Python found. ReShade's 'glad' dependency generates its OpenGL loader with it." }

    & $python -m venv $VenvDir
}

$env:PATH = "$VenvDir\Scripts;$env:PATH"

# --- build --------------------------------------------------------------------------------------
#
# The solution, not the project: Common.props derives OutDir/IntDir from $(SolutionDir), which is
# undefined when MSBuild is pointed at ReShade.vcxproj. And the platform is called '64-bit'.

Write-Head "Building ReShade (Release | 64-bit)"
# PlatformToolset is forced: every ReShade vcxproj pins v141, which VS 2026 does not carry (it ships v145 only).
& $MSBuild (Join-Path $SrcDir 'ReShade.sln') /t:ReShade /p:Configuration=Release '/p:Platform=64-bit' /p:PlatformToolset=v145 /v:minimal /nologo /m
if ($LASTEXITCODE -ne 0) { throw "ReShade build failed." }

$output = Join-Path $SrcDir 'bin\x64\Release\ReShade64.dll'
if (-not (Test-Path -LiteralPath $output)) { throw "Build reported success but '$output' is missing." }

$info = Get-Item -LiteralPath $output
Write-Host ''
Write-Host ("Built {0}  ({1:N0} bytes, {2})" -f $output, $info.Length, $info.LastWriteTime) -ForegroundColor Green
Write-Host "Deploy this as dxgi.dll." -ForegroundColor Green
