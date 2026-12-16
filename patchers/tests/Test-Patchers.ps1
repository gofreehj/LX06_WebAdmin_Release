<#
.SYNOPSIS
    Automated regression test suite for LX06 companion script patchers (music & news).
#>
[CmdletBinding()]
param(
    [string]$SourceDir
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$patchersRoot = Split-Path $PSScriptRoot -Parent
$repoRoot     = Split-Path $patchersRoot -Parent
. (Join-Path $patchersRoot 'lib\PatcherCommon.ps1')

if (-not $SourceDir) {
    $SourceDir = Find-LatestOfficialScriptDir -RepoRoot $repoRoot
}
if (-not $SourceDir -or -not (Test-Path -LiteralPath $SourceDir -PathType Container)) {
    throw "未找到官方脚本目录，请通过 -SourceDir 指定。"
}

$officialMusic = Join-Path $SourceDir 'online_music_mcp.sh'
$officialNews  = Join-Path $SourceDir 'news_mcp.sh'
$musicPatcher  = Join-Path $patchersRoot 'music\patch-online-music.ps1'
$newsPatcher   = Join-Path $patchersRoot 'news\patch-news.ps1'

$tmp = Join-Path $env:TEMP ("lx06-patcher-test-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

$passed = 0
$failed = 0

function Invoke-TestCase {
    param([string]$Name, [scriptblock]$Body)
    try {
        & $Body
        Write-Host "[PASS] $Name" -ForegroundColor Green
        $script:passed++
    } catch {
        Write-Host "[FAIL] $Name :: $($_.Exception.Message)" -ForegroundColor Red
        $script:failed++
    }
}

function Assert-True {
    param([bool]$Cond, [string]$Msg)
    if (-not $Cond) { throw $Msg }
}

function Assert-Throws {
    param([scriptblock]$Body, [string]$ExpectedPattern)
    $threw = $false
    $msg = ''
    try {
        & $Body
    } catch {
        $threw = $true
        $msg = $_.Exception.Message
    }
    if (-not $threw) {
        throw "期望抛出异常（匹配 '$ExpectedPattern'），但命令成功返回。"
    }
    if ($ExpectedPattern -and ($msg -notmatch $ExpectedPattern)) {
        throw "异常消息未匹配 '$ExpectedPattern'，实际消息: $msg"
    }
}

try {
    $outMusic = Join-Path $tmp 'online_music_mcp.sh'
    $outNews  = Join-Path $tmp 'news_mcp.sh'

    Invoke-TestCase 'Music: patch official script & verify schema/payload/syntax' {
        & $musicPatcher -InputPath $officialMusic -OutputPath $outMusic | Out-Null
        Assert-NoBomNoCr -Path $outMusic
        $txt = Read-Utf8LfText -Path $outMusic
        Assert-True ($txt -match '(?m)^# LX06-LOG-NAME: 音乐 Plus$') 'LOG-NAME 未更新为 音乐 Plus'
        $vm = [regex]::Match($txt, '(?m)^# LX06-SCRIPT-VERSION: ([^\n]+)$')
        Assert-True $vm.Success '缺少 LX06-SCRIPT-VERSION'
        Assert-Lx06ScriptVersion -Version $vm.Groups[1].Value
        Assert-True ($vm.Groups[1].Value -cmatch '^V\d{8}-sh[1-9]\d*$') "期望 -sh 版本标识，实际: $($vm.Groups[1].Value)"
        Assert-True ($txt -match '(?m)^# LX06-PATCH-TAG: V\d{8}-rc\d+-qishui-pcm$') '缺少 LX06-PATCH-TAG'
        Assert-True ($txt -match '(?m)^# LX06-QISHUI-FALLBACK: 1$') '缺少 QISHUI 标记'
        Assert-True ($txt -match '\(\?<歌手>\.\+\)') 'Extension JSON 中的命名捕获组 < > 被错误转义'
        $m = [regex]::Match($txt, '(?m)^# LX06-EXTENSION-BEGIN\n# (\{[^\n]+\})\n# LX06-EXTENSION-END$')
        Assert-True $m.Success 'Extension JSON 块缺失'
        $schema = $m.Groups[1].Value | ConvertFrom-Json
        $fnames = @($schema.fields | ForEach-Object { $_.name })
        foreach ($req in @('src_bili', 'src_douyin', 'src_qishui', 'source_order')) {
            Assert-True ($fnames -contains $req) "Extension fields 缺少 $req"
        }
        Assert-True (-not ($fnames -contains 'music_source_priority')) '旧字段 music_source_priority 未移除'
        $saveAct = @($schema.actions | Where-Object { $_.id -eq 'save' })[0]
        foreach ($req in @('src_bili', 'src_douyin', 'src_qishui', 'source_order')) {
            Assert-True (@($saveAct.fields) -contains $req) "save action 缺少 $req"
        }
    }

    Invoke-TestCase 'News: patch official script & verify dynamic SHA256/schema/binaries/syntax' {
        & $newsPatcher -InputPath $officialNews -OutputPath $outNews | Out-Null
        Assert-NoBomNoCr -Path $outNews
        $origTxt = Read-Utf8LfText -Path $officialNews
        $txt = Read-Utf8LfText -Path $outNews
        $origSha = ([regex]::Match($origTxt, 'helper_path mcp-web-tool ([0-9a-f]{64}) emit_web_gz')).Groups[1].Value
        $vm = [regex]::Match($txt, '(?m)^# LX06-SCRIPT-VERSION: ([^\n]+)$')
        Assert-True $vm.Success '缺少 LX06-SCRIPT-VERSION'
        Assert-Lx06ScriptVersion -Version $vm.Groups[1].Value
        Assert-True ($vm.Groups[1].Value -cmatch '^V\d{8}-sh[1-9]\d*$') "期望 -sh 版本标识，实际: $($vm.Groups[1].Value)"
        Assert-True ($txt -match '(?m)^# LX06-PATCH-TAG: V\d{8}-rc\d+-plus$') '缺少 LX06-PATCH-TAG'
        Assert-True ($txt -match '(?m)^# LX06-LOG-NAME: 网络搜索 Plus$') 'LOG-NAME 未更新'
        Assert-True ($txt -match '金价\|油价\|') '通道词未合并油价'
        Assert-True ($txt -match '近况\|搜索\|搜一下\|联网搜\)\.\*\$') '通道词未合并联网搜'
        Assert-True ($txt.Contains("helper_path mcp-web-tool $origSha emit_web_gz")) '未动态写入官方 mcp-web-tool SHA256'
        Assert-True ($txt -match 'Preserve explicit model-provided topics and dates') '未保留官方新版 dated_request topic 解析逻辑'
        $m = [regex]::Match($txt, '(?m)^# LX06-EXTENSION-BEGIN\n# (\{[^\n]+\})\n# LX06-EXTENSION-END$')
        $schema = $m.Groups[1].Value | ConvertFrom-Json
        $aids = @($schema.actions | ForEach-Object { $_.id })
        Assert-True ($aids -contains 'test-weather' -and $aids -contains 'test-search') '缺少测试按钮 action'
        Assert-True (@($schema.conditions).Count -ge 2 -and @($schema.visibility).Count -ge 7) '缺少条件显隐规则'
    }

    Invoke-TestCase 'Upgrade resilience: Music preserves future official field & new version tag' {
        $fakeMusic = Join-Path $tmp 'fake_rc199_music.sh'
        $fakeOut   = Join-Path $tmp 'fake_rc199_music_out.sh'
        $src = (Read-Utf8LfText -Path $officialMusic) -replace '(?m)^# LX06-SCRIPT-VERSION: [^\n]+$', '# LX06-SCRIPT-VERSION: V20261231-rc199'
        $src = Update-Lx06ExtensionJson -Text $src -Transform {
            param($s)
            $list = New-Object System.Collections.ArrayList
            foreach ($f in @($s.fields)) { [void]$list.Add($f) }
            [void]$list.Add([ordered]@{ name = 'future_flag'; label = '未来官方开关'; type = 'checkbox'; widget = 'switch'; default = 'false' })
            $s.fields = @($list)
            return $s
        }
        Write-Utf8LfText -Path $fakeMusic -Content $src
        & $musicPatcher -InputPath $fakeMusic -OutputPath $fakeOut | Out-Null
        $patched = Read-Utf8LfText -Path $fakeOut
        Assert-True ($patched -match '(?m)^# LX06-SCRIPT-VERSION: V20261231-sh199$') '未继承未来版本号（-sh199）'
        Assert-True ($patched -match '(?m)^# LX06-PATCH-TAG: V20261231-rc199-qishui-pcm$') '未写入未来 PATCH-TAG'
        Assert-True ($patched.Contains('"name":"future_flag"')) '未来官方新增字段被意外覆盖'
    }

    Invoke-TestCase 'Upgrade resilience: News inherits future SHA256, version & new official field' {
        $fakeNews = Join-Path $tmp 'fake_rc199_news.sh'
        $fakeOut  = Join-Path $tmp 'fake_rc199_news_out.sh'
        $newSha   = 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'
        $src = (Read-Utf8LfText -Path $officialNews) -replace '(?m)^# LX06-SCRIPT-VERSION: [^\n]+$', '# LX06-SCRIPT-VERSION: V20261231-rc199'
        $src = [regex]::Replace($src, 'helper_path mcp-web-tool [0-9a-f]{64} emit_web_gz', "helper_path mcp-web-tool $newSha emit_web_gz")
        $src = Update-Lx06ExtensionJson -Text $src -Transform {
            param($s)
            $list = New-Object System.Collections.ArrayList
            foreach ($f in @($s.fields)) { [void]$list.Add($f) }
            [void]$list.Add([ordered]@{ name = 'future_opt'; label = '未来官方项'; type = 'text'; default = 'ok' })
            $s.fields = @($list)
            return $s
        }
        Write-Utf8LfText -Path $fakeNews -Content $src
        & $newsPatcher -InputPath $fakeNews -OutputPath $fakeOut | Out-Null
        $patched = Read-Utf8LfText -Path $fakeOut
        Assert-True ($patched -match '(?m)^# LX06-SCRIPT-VERSION: V20261231-sh199$') '未继承未来版本号（-sh199）'
        Assert-True ($patched -match '(?m)^# LX06-PATCH-TAG: V20261231-rc199-plus$') '未写入未来 PATCH-TAG'
        $shaCount = ([regex]::Matches($patched, [regex]::Escape("helper_path mcp-web-tool $newSha emit_web_gz"))).Count
        Assert-True ($shaCount -eq 3) "期望 helper_path 使用新 SHA256 共 3 次（calendar_backup + weather_via_builtin + search_via_builtin），实际 $shaCount 次"
        Assert-True ($patched.Contains('"name":"future_opt"')) '未来官方新增字段被意外覆盖'
    }

    Invoke-TestCase 'Guard: reject double-patching & wrong input script' {
        Assert-Throws { & $musicPatcher -InputPath $outMusic -OutputPath (Join-Path $tmp 'dup_m.sh') | Out-Null } '已打过汽水补丁'
        Assert-Throws { & $newsPatcher  -InputPath $outNews  -OutputPath (Join-Path $tmp 'dup_n.sh') | Out-Null } '已打过网络搜索 Plus 补丁'
        Assert-Throws { & $musicPatcher -InputPath $officialNews -OutputPath (Join-Path $tmp 'wrong_m.sh') | Out-Null } '不是官方 online_music_mcp.sh'
        Assert-Throws { & $newsPatcher  -InputPath $officialMusic -OutputPath (Join-Path $tmp 'wrong_n.sh') | Out-Null } '不是官方 news_mcp.sh'
    }

    Invoke-TestCase 'Guard: fail-fast with hook name when official anchor breaks' {
        $brokenM = Join-Path $tmp 'broken_music.sh'
        $mTxt = (Read-Utf8LfText -Path $officialMusic).Replace('public_pinned_eof()', 'public_pinned_eof_v2()')
        Write-Utf8LfText -Path $brokenM -Content $mTxt
        Assert-Throws { & $musicPatcher -InputPath $brokenM -OutputPath (Join-Path $tmp 'bm_out.sh') | Out-Null } 'pcm\.pinned_eof'

        $brokenN = Join-Path $tmp 'broken_news.sh'
        $nTxt = (Read-Utf8LfText -Path $officialNews).Replace("out=`$(search '热点新闻') || out=''", "out=`$(search_v2 '热点新闻') || out=''")
        Write-Utf8LfText -Path $brokenN -Content $nTxt
        Assert-Throws { & $newsPatcher -InputPath $brokenN -OutputPath (Join-Path $tmp 'bn_out.sh') | Out-Null } 'mcp_tool\.headline_pipeline'
    }

    Invoke-TestCase 'CLI: patch-all defaults to <SourceDir>\patched-<version> and Find-LatestOfficialScriptDir skips it' {
        $mockSrc = Join-Path $tmp 'mock-official'
        New-Item -ItemType Directory -Force -Path $mockSrc | Out-Null
        Copy-Item -LiteralPath $officialMusic -Destination (Join-Path $mockSrc 'online_music_mcp.sh')
        Copy-Item -LiteralPath $officialNews  -Destination (Join-Path $mockSrc 'news_mcp.sh')
        $verTag = Get-ScriptVersionTag -Path $officialMusic
        $patchAll = Join-Path $patchersRoot 'patch-all.ps1'
        & $patchAll -SourceDir $mockSrc -SkipSyntaxCheck | Out-Null
        $expectedDir = Join-Path $mockSrc "patched-$verTag"
        Assert-True (Test-Path -LiteralPath (Join-Path $expectedDir 'online_music_mcp.sh') -PathType Leaf) "默认输出目录下缺少 online_music_mcp.sh: $expectedDir"
        Assert-True (Test-Path -LiteralPath (Join-Path $expectedDir 'news_mcp.sh') -PathType Leaf) "默认输出目录下缺少 news_mcp.sh: $expectedDir"
        $discovered = Find-LatestOfficialScriptDir -RepoRoot $repoRoot
        Assert-True ($discovered -notmatch '\\patched-') "Find-LatestOfficialScriptDir 误选中了 patched 目录: $discovered"
    }

    $sh = Find-GitSh
    if ($sh) {
        Invoke-TestCase 'Runtime shell unit tests: qishui.sh & plus.sh helpers' {
            $qishuiMod = (Join-Path $patchersRoot 'music\modules\qishui.sh') -replace '\\', '/'
            $plusMod   = (Join-Path $patchersRoot 'news\modules\plus.sh') -replace '\\', '/'
            $testSh    = Join-Path $tmp 'unit_test.sh'
            $shCode = @'
#!/bin/sh
set -eu
state_dir=/tmp
tab='	'
newline='
'
. "__QISHUI_MOD__"

qs_cdn_url 'https://v3-dy.365yg.com/audio.m4a?a=1&b=2'
! qs_cdn_url 'http://v3-dy.365yg.com/audio.m4a'
! qs_cdn_url 'https://a.com/x"y'
! qs_cdn_url 'https://a.com/x\y'
! qs_cdn_url 'https://a.com/x y'
n=$(qs_nonce)
case "$n" in [0-9][0-9][0-9][0-9][0-9]) ;; *) echo "BAD_NONCE=$n" >&2; exit 1;; esac

. "__PLUS_MOD__"
is_true true && is_true 1 && is_true yes && is_true on
! is_true false && ! is_true 0 && ! is_true ''
[ "$(ms_to_max_sec 500)" = 3 ]
[ "$(ms_to_max_sec 8000)" = 8 ]
[ "$(ms_to_max_sec 99999)" = 20 ]
[ "$(ms_to_max_sec abc)" = 8 ]
[ "$(ms_to_conn_sec 15)" = 8 ]
[ "$(ms_to_conn_sec 5)" = 5 ]
[ "$(search_infer_time_range '今天最新新闻')" = day ]
[ "$(search_infer_time_range '最近一周大事')" = week ]
[ "$(search_infer_time_range '这个月行情')" = month ]
[ "$(search_infer_time_range '今年放假安排')" = year ]
[ "$(AX5_SEARCH_MAX_RESULTS=9 search_max_results)" = 5 ]
[ "$(AX5_SEARCH_MAX_RESULTS=0 search_max_results)" = 1 ]
[ "$(ax5_clean_text '  hello   world  ')" = 'hello world' ]
[ "$(ax5_sanitize_weather_city '我在呢请说下子')" = '' ]
[ "$(ax5_sanitize_weather_city '我在呢，请说下子北京')" = '北京' ]
[ "$(ax5_sanitize_weather_city '小爱同学帮我讲一下上海')" = '上海' ]
[ "$(ax5_sanitize_weather_city '呼和浩特')" = '呼和浩特' ]
[ "$(ax5_sanitize_weather_city '阿克苏')" = '阿克苏' ]
[ "$(ax5_sanitize_weather_city '西双版纳')" = '西双版纳' ]
[ "$(ax5_sanitize_weather_city '查询下')" = '' ]
[ "$(qweather_date_label '2026-12-14' '2026-12-14' '2026-12-15' '2026-12-16' '2026-12-17')" = '今天' ]
[ "$(qweather_date_label '2026-12-17' '2026-12-14' '2026-12-15' '2026-12-16' '2026-12-17')" = '大后天' ]
[ "$(qweather_date_label '2026-12-18' '2026-12-14' '2026-12-15' '2026-12-16' '2026-12-17')" = '12月18日' ]
[ "$(qweather_date_label '2027-01-05' '2026-12-14' '2026-12-15' '2026-12-16' '2026-12-17')" = '1月5日' ]
[ "$(qweather_infer_request_span '未来7天天气')" = 'forecast 7' ]
[ "$(qweather_infer_request_span '未来一周北京天气')" = 'forecast 7' ]
[ "$(qweather_infer_request_span '最近5天天气')" = 'forecast 5' ]
[ "$(qweather_infer_request_span '最近3天的天气')" = 'forecast 3' ]
[ "$(qweather_infer_request_span '大后天天气怎么样')" = 'day_offset 3' ]
[ "$(qweather_infer_request_span '12月18日上海天气' 1797206400)" = 'range 2026-12-18 2026-12-18' ]
! qweather_infer_request_span '昨天天气怎么样'
cfg=$(mktemp)
ax5_write_auth_cfg "$cfg" '  Bearer sk-abc"123\456  '
grep -Fq 'header = "Authorization: Bearer sk-abc\"123\\456"' "$cfg"
rm -f "$cfg"
echo "UNIT_OK"
'@
            $shCode = $shCode.Replace('__QISHUI_MOD__', $qishuiMod).Replace('__PLUS_MOD__', $plusMod)
            Write-Utf8LfText -Path $testSh -Content $shCode
            $res = & $sh $testSh 2>&1
            Assert-True ($LASTEXITCODE -eq 0 -and ($res -join "`n") -match 'UNIT_OK') "Shell 单测失败: $($res -join '; ')"
        }
    }
} finally {
    Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host ""
Write-Host "测试汇总: PASS=$passed FAIL=$failed"
if ($failed -gt 0) { exit 1 }
