[CmdletBinding()]
param([string]$GameRoot='D:\Xbox\Xbox 360\My Projects\Mercenaries - Xbox 360',[switch]$BuildBatch)
# RS17: stage by default; -BuildBatch compiles one XEX. Never deploys.
$ErrorActionPreference='Stop'
Set-StrictMode -Version Latest
$repo=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..\..\..\..'))
$target=Join-Path $repo 'build\phase6_integration_map\k1_rs17_missing_functions'
& (Join-Path $repo '.venv\Scripts\python.exe') (Join-Path $PSScriptRoot 'Stage-K1RS17MissingFunctions.py') --xbe (Join-Path $GameRoot 'default.xbe')
if($LASTEXITCODE -ne 0){throw '[K1-RS17] Staging failed'}
if(-not $BuildBatch){return}
$out=Join-Path $target 'xdk'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$xex=Join-Path $out 'Merc-K1-RS17-MissingFunctions.xex'
& (Join-Path $repo 'ports\mercenaries\xbox360\phase6_native_graphics\Invoke-VS17Xbox360Build.ps1') `
    -GeneratedMain (Join-Path $target 'main.cpp') `
    -GeneratedEnv (Join-Path $repo 'build\phase6_native_graphics\rocket_frontier_journal_xdk\phase5_env.cpp') `
    -GeneratedShardDir (Join-Path $target 'translated_shards') `
    -ExpectedBuildTag 'P6DQ-R51-MM173-FRAME-20261029-A' -ExpectedEnvCookie 'phase6dq_env_build_cookie' `
    -SolutionRoot (Join-Path $GameRoot 'Mercenaries-PPC-Port') -SkipClean `
    -CleanLog (Join-Path $out 'xdk-clean.log') -BuildLog (Join-Path $out 'xdk-build.log') -PublishedXex $xex
if(!(Test-Path -LiteralPath $xex -PathType Leaf)){throw '[K1-RS17] XEX not published'}
Get-FileHash -LiteralPath $xex -Algorithm SHA256 | Format-List
Write-Host '[K1-RS17] XDK PASS. NOT hardware verified.'
