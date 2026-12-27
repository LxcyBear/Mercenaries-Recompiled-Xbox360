[CmdletBinding()]
param(
    [switch]$BuildBatch,
    [string]$SolutionRoot='D:\Xbox\Xbox 360\My Projects\Mercenaries - Xbox 360\Mercenaries-PPC-Port'
)
# RS16: stage + host test by default; -BuildBatch compiles one XEX. Never deploys.
$ErrorActionPreference='Stop'
Set-StrictMode -Version Latest
$repo=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..\..\..\..'))
$root=Join-Path $repo 'build\phase6_integration_map'
$parent=Join-Path $root 'k1_rs15_bounded_apc_ceiling_repair'
$target=Join-Path $root 'k1_rs16_readfileex_semantics'
$source=Join-Path $target 'main.cpp'
$py=Join-Path $repo '.venv\Scripts\python.exe'
& $py (Join-Path $PSScriptRoot 'Stage-K1RS16ReadFileExSemantics.py') `
    --parent (Join-Path $parent 'main.cpp') --manifest (Join-Path $parent 'rs15-manifest.json') `
    --out $source --out-manifest (Join-Path $target 'rs16-manifest.json')
if($LASTEXITCODE -ne 0){throw '[K1-RS16] Staging failed'}

# Host test: compile the staged functions themselves, not a copy of them.
$host_=Join-Path $target 'host_test'
New-Item -ItemType Directory -Force -Path $host_ | Out-Null
$text=[IO.File]::ReadAllText($source).Replace("`r`n","`n")
function Get-Span([string]$from,[string]$to){
    $a=$text.IndexOf($from,[StringComparison]::Ordinal)
    if($a -lt 0){throw "[K1-RS16] Host test anchor missing: $from"}
    $b=$text.IndexOf($to,$a,[StringComparison]::Ordinal)
    if($b -lt 0){throw "[K1-RS16] Host test anchor missing: $to"}
    return $text.Substring($a,$b-$a)
}
$inl=(Get-Span "/* K1-RS16: FIFO of completed" "void phase5h_nt_read_file(uint32_t savedEsp)`n{") +
     (Get-Span "void phase5h_nt_read_file(uint32_t savedEsp)`n{" "`nuint32_t phase5ah_write_status_from_error") +
     (Get-Span "static uint32_t s_phase6btKeDelayCallCount" "static uint32_t s_phase6buObRefProbeCount")
[IO.File]::WriteAllText((Join-Path $host_ 'rs16_extract.inl'),$inl)
$vs='C:\Program Files (x86)\Microsoft Visual Studio\2017\Community\VC\Auxiliary\Build\vcvars32.bat'
$cpp=Join-Path $PSScriptRoot 'Test-K1RS16ReadFileExHost.cpp'
$cmd=Join-Path $host_ 'build.cmd'
[IO.File]::WriteAllText($cmd,"@call `"$vs`" >nul`r`n@cl /nologo /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS /I`"$host_`" /Fo`"$host_\\`" /Fe`"$host_\rs16_host.exe`" `"$cpp`"`r`n")
& cmd.exe /c $cmd
if($LASTEXITCODE -ne 0){throw '[K1-RS16] Host test compile failed'}
& (Join-Path $host_ 'rs16_host.exe') (Join-Path $host_ 'locked-test.bin')
if($LASTEXITCODE -ne 0){throw '[K1-RS16] Host test failed'}
if(-not $BuildBatch){Write-Host '[K1-RS16] SOURCE + HOST PASS. Use -BuildBatch for the XEX.';return}

$out=Join-Path $target 'xdk'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$xex=Join-Path $out 'Merc-K1-RS16-ReadFileExSemantics.xex'
& (Join-Path $repo 'ports\mercenaries\xbox360\phase6_native_graphics\Invoke-VS17Xbox360Build.ps1') `
    -GeneratedMain $source `
    -GeneratedEnv (Join-Path $repo 'build\phase6_native_graphics\rocket_frontier_journal_xdk\phase5_env.cpp') `
    -GeneratedShardDir (Join-Path $parent 'translated_shards') `
    -ExpectedBuildTag 'P6DQ-R51-MM173-FRAME-20261029-A' -ExpectedEnvCookie 'phase6dq_env_build_cookie' `
    -SolutionRoot $SolutionRoot -SkipClean `
    -CleanLog (Join-Path $out 'xdk-clean.log') -BuildLog (Join-Path $out 'xdk-build.log') -PublishedXex $xex
if(!(Test-Path -LiteralPath $xex -PathType Leaf)){throw '[K1-RS16] XEX not published'}
Get-FileHash -LiteralPath $xex -Algorithm SHA256 | Format-List
Write-Host '[K1-RS16] XDK PASS. NOT hardware verified. Watch for: K1-RS16-READFILEEX-SEMANTICS-20261226 BOOT'
