<#
.SYNOPSIS
    Unified entrypoint to patch official LX06 online_music_mcp.sh and news_mcp.sh.
.EXAMPLE
    .\patchers\patch-all.ps1
    .\patchers\patch-all.ps1 -SourceDir "D:\Tools\LX06_WebAdmin_Release\releases\LX06OTA-and-Scripts-V20261214-rc136\固件升级包和脚本\12个配套脚本"
    .\patchers\patch-all.ps1 -Only music -OutputDir "D:\Tools\LX06_WebAdmin_Release\releases\custom-out"
#>
[CmdletBinding()]
param(
    [string]$SourceDir,

    [string]$OutputDir,

    [ValidateSet('all', 'music', 'news')]
    [string]$Only = 'all',

    [switch]$SkipSyntaxCheck
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'lib\PatcherCommon.ps1')

if (-not $SourceDir) {
    $SourceDir = Find-LatestOfficialScriptDir -RepoRoot $repoRoot
    if (-not $SourceDir) {
        throw "未在 releases/ 下自动找到官方 12个配套脚本 目录，请通过 -SourceDir 手动指定。"
    }
}
if (-not (Test-Path -LiteralPath $SourceDir -PathType Container)) {
    throw "官方脚本目录不存在: $SourceDir"
}

if (-not $OutputDir) {
    $probeFile = if ($Only -eq 'news') { Join-Path $SourceDir 'news_mcp.sh' } else { Join-Path $SourceDir 'online_music_mcp.sh' }
    $verTag = Get-ScriptVersionTag -Path $probeFile
    $OutputDir = Join-Path $SourceDir "patched-$verTag"
}
if (-not (Test-Path -LiteralPath $OutputDir)) {
    New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
}

Write-Host "=== LX06 Companion Script Patcher ==="
Write-Host "Source : $SourceDir"
Write-Host "Output : $OutputDir"
Write-Host "Target : $Only"
Write-Host ""

$commonArgs = @{}
if ($SkipSyntaxCheck) { $commonArgs['SkipSyntaxCheck'] = $true }

if ($Only -in @('all', 'music')) {
    $musicIn  = Join-Path $SourceDir 'online_music_mcp.sh'
    $musicOut = Join-Path $OutputDir 'online_music_mcp.sh'
    & (Join-Path $PSScriptRoot 'music\patch-online-music.ps1') -InputPath $musicIn -OutputPath $musicOut @commonArgs
}

if ($Only -in @('all', 'news')) {
    $newsIn  = Join-Path $SourceDir 'news_mcp.sh'
    $newsOut = Join-Path $OutputDir 'news_mcp.sh'
    & (Join-Path $PSScriptRoot 'news\patch-news.ps1') -InputPath $newsIn -OutputPath $newsOut @commonArgs
}

Write-Host ""
Write-Host "全部补丁构建并校验完成。"
