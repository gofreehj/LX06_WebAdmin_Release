# Shared semantic patcher library for LX06 companion scripts (PowerShell 5.1+)
Set-StrictMode -Version Latest

$script:Utf8NoBom = New-Object System.Text.UTF8Encoding($false)

function Read-Utf8LfText {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "输入文件不存在: $Path"
    }
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF) {
        $text = [System.Text.Encoding]::UTF8.GetString($bytes, 3, $bytes.Length - 3)
    } else {
        $text = [System.Text.Encoding]::UTF8.GetString($bytes)
    }
    return $text.Replace("`r`n", "`n").Replace("`r", "`n")
}

function Write-Utf8LfText {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][string]$Content
    )
    $parent = Split-Path -Path $Path -Parent
    if ($parent -and -not (Test-Path -LiteralPath $parent)) {
        New-Item -ItemType Directory -Force -Path $parent | Out-Null
    }
    $normalized = $Content.Replace("`r`n", "`n").Replace("`r", "`n")
    [System.IO.File]::WriteAllText($Path, $normalized, $script:Utf8NoBom)
}

function Assert-NoBomNoCr {
    param([Parameter(Mandatory = $true)][string]$Path)
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF) {
        throw "编码校验失败（含 UTF-8 BOM）: $Path"
    }
    if ([Array]::IndexOf($bytes, [byte]13) -ge 0) {
        throw "换行校验失败（含 CR/CRLF）: $Path"
    }
}

function Invoke-ExactReplace {
    param(
        [Parameter(Mandatory = $true)][string]$Text,
        [Parameter(Mandatory = $true)][string]$Target,
        [Parameter(Mandatory = $true)][string]$Replacement,
        [Parameter(Mandatory = $true)][string]$HookName
    )
    $t = $Target.Replace("`r`n", "`n")
    $r = $Replacement.Replace("`r`n", "`n")
    $idx = $Text.IndexOf($t, [System.StringComparison]::Ordinal)
    if ($idx -lt 0) {
        $preview = ($t -split "`n" | Select-Object -First 2) -join ' | '
        if ($preview.Length -gt 120) { $preview = $preview.Substring(0, 120) + '...' }
        throw "[Hook 失效: $HookName] 未匹配到目标锚点（官方脚本可能已重构该处）。锚点预览: $preview"
    }
    $idx2 = $Text.IndexOf($t, $idx + 1, [System.StringComparison]::Ordinal)
    if ($idx2 -ge 0) {
        throw "[Hook 歧义: $HookName] 目标锚点出现多次，为防止误改已中止。"
    }
    return $Text.Substring(0, $idx) + $r + $Text.Substring($idx + $t.Length)
}

function Invoke-RegexSingleReplace {
    param(
        [Parameter(Mandatory = $true)][string]$Text,
        [Parameter(Mandatory = $true)][string]$Pattern,
        [Parameter(Mandatory = $true)][string]$Replacement,
        [Parameter(Mandatory = $true)][string]$HookName
    )
    $matches = [regex]::Matches($Text, $Pattern, [System.Text.RegularExpressions.RegexOptions]::Multiline)
    if ($matches.Count -eq 0) {
        throw "[Hook 失效: $HookName] 正则锚点未命中: $Pattern"
    }
    if ($matches.Count -gt 1) {
        throw "[Hook 歧义: $HookName] 正则锚点命中 $($matches.Count) 次，已中止: $Pattern"
    }
    $m = $matches[0]
    $expanded = $m.Result($Replacement)
    return $Text.Substring(0, $m.Index) + $expanded + $Text.Substring($m.Index + $m.Length)
}

function Assert-Lx06ScriptVersion {
    param([Parameter(Mandatory = $true)][string]$Version)
    # Match exact rules in kws/lx06-installer/hooks/webd/app-script-version.h:
    # len 13..20, V + valid YYYYMMDD + (-rc|-sh) + [1-9][0-9]*
    if ($Version.Length -lt 13 -or $Version.Length -gt 20) {
        throw "LX06-SCRIPT-VERSION 长度不合规（需 13..20 字符）: '$Version'"
    }
    if ($Version -cnotmatch '^V(\d{4})(\d{2})(\d{2})-(rc|sh)([1-9]\d*)$') {
        throw "LX06-SCRIPT-VERSION 格式不合规（webd 仅识别 VYYYYMMDD-(rc|sh)<正整数>）: '$Version'"
    }
    $y = [int]$Matches[1]; $mo = [int]$Matches[2]; $d = [int]$Matches[3]
    try {
        $null = [datetime]::new($y, $mo, $d)
    } catch {
        throw "LX06-SCRIPT-VERSION 日期非法: '$Version'"
    }
}

function Update-ScriptVersionHeader {
    param(
        [Parameter(Mandatory = $true)][string]$Text,
        [Parameter(Mandatory = $true)][string]$PatchTag
    )
    $m = [regex]::Match($Text, '(?m)^# LX06-SCRIPT-VERSION: ([^\n]+)$')
    if (-not $m.Success) {
        throw "未找到 # LX06-SCRIPT-VERSION: 头，无法识别官方版本号。"
    }
    $origVer = $m.Groups[1].Value.Trim()
    # webd (app-script-version.h) strictly validates VYYYYMMDD-(rc|sh)[1-9][0-9]* (<=20 chars).
    # Switch official -rcN to -shN so WebAdmin displays the version AND clearly distinguishes patched builds.
    if ($origVer -cmatch '^(V\d{8})-(?:rc|sh)([1-9]\d*)$') {
        $newVer = "$($Matches[1])-sh$($Matches[2])"
    } else {
        throw "官方版本号 '$origVer' 不符合 VYYYYMMDD-rcN 格式，无法生成合规补丁版本号。"
    }
    Assert-Lx06ScriptVersion -Version $newVer
    $patchFull = "$origVer-$PatchTag"
    $replacement = "# LX06-SCRIPT-VERSION: $newVer`n# LX06-PATCH-TAG: $patchFull"
    $updated = $Text.Substring(0, $m.Index) + $replacement + $Text.Substring($m.Index + $m.Length)
    return @{
        Text      = $updated
        OrigVer   = $origVer
        NewVer    = $newVer
        PatchTag  = $patchFull
    }
}

function ConvertTo-Lx06CompactJson {
    param([Parameter(Mandatory = $true)]$Object)
    $json = $Object | ConvertTo-Json -Depth 16 -Compress
    # PowerShell 5.1 escapes < > & ' as \u003c \u003e \u0026 \u0027; restore safe chars
    # so regex named groups like (?<歌手>.+) and UI labels stay verbatim for firmware ext_parse.
    $json = $json.Replace('\u003c', '<').Replace('\u003e', '>').Replace('\u0026', '&').Replace('\u0027', "'")
    # Re-parse to guarantee 100% valid JSON.
    $null = $json | ConvertFrom-Json
    return $json
}

function Assert-Lx06ExtensionSchema {
    param(
        [Parameter(Mandatory = $true)][string]$JsonText,
        [Parameter(Mandatory = $true)]$SchemaObj
    )
    # Match exact firmware limits in kws/lx06-installer/hooks/webd/app-extension.h
    $byteLen = $script:Utf8NoBom.GetByteCount($JsonText)
    if ($byteLen -gt 16384) {
        throw "扩展配置 JSON 超过固件 EXT_CAP (16384 字节) 上限: 当前 $byteLen 字节"
    }
    $fields = @($SchemaObj.fields)
    if ($fields.Count -gt 28) {
        throw "扩展配置 fields 超过固件 EXT_FIELDS (28) 上限: 当前 $($fields.Count)"
    }
    foreach ($f in $fields) {
        $nLen = $script:Utf8NoBom.GetByteCount([string]$f.name)
        if ($nLen -eq 0 -or $nLen -gt 32) {
            throw "扩展字段名长度超限 (1..32): $($f.name) ($nLen 字节)"
        }
    }
    $actions = @($SchemaObj.actions)
    if ($actions.Count -gt 12) {
        throw "扩展配置 actions 超过固件 EXT_ACTIONS (12) 上限: 当前 $($actions.Count)"
    }
    foreach ($a in $actions) {
        $aLen = $script:Utf8NoBom.GetByteCount([string]$a.id)
        if ($aLen -eq 0 -or $aLen -gt 32) {
            throw "扩展动作 ID 长度超限 (1..32): $($a.id) ($aLen 字节)"
        }
    }
}

function Update-Lx06ExtensionJson {
    param(
        [Parameter(Mandatory = $true)][string]$Text,
        [Parameter(Mandatory = $true)][scriptblock]$Transform
    )
    $pattern = '(?m)^# LX06-EXTENSION-BEGIN\n# (\{[^\n]+\})\n# LX06-EXTENSION-END$'
    $matches = [regex]::Matches($Text, $pattern)
    if ($matches.Count -ne 1) {
        throw "LX06-EXTENSION JSON 块匹配异常（期望 1 次，实际 $($matches.Count) 次）"
    }
    $m = $matches[0]
    $rawJson = $m.Groups[1].Value
    $schema = $rawJson | ConvertFrom-Json
    $newSchema = & $Transform $schema
    if ($null -eq $newSchema) { $newSchema = $schema }
    $compact = ConvertTo-Lx06CompactJson -Object $newSchema
    Assert-Lx06ExtensionSchema -JsonText $compact -SchemaObj $newSchema
    $block = "# LX06-EXTENSION-BEGIN`n# $compact`n# LX06-EXTENSION-END"
    return $Text.Substring(0, $m.Index) + $block + $Text.Substring($m.Index + $m.Length)
}

function Find-GitSh {
    $candidates = @(
        'C:\Program Files\Git\bin\sh.exe',
        'C:\Program Files\Git\usr\bin\sh.exe',
        'C:\Program Files (x86)\Git\bin\sh.exe'
    )
    foreach ($c in $candidates) {
        if (Test-Path -LiteralPath $c -PathType Leaf) { return $c }
    }
    $cmd = Get-Command sh.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    return $null
}

function Test-ShellSyntax {
    param([Parameter(Mandatory = $true)][string]$Path)
    $sh = Find-GitSh
    if (-not $sh) {
        Write-Warning "未检测到 sh.exe，跳过 shell 语法检查（sh -n）。"
        return $false
    }
    $err = & $sh -n $Path 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "Shell 语法检查失败 ($Path):`n$($err -join "`n")"
    }
    return $true
}

function Get-ScriptVersionTag {
    param([Parameter(Mandatory = $true)][string]$Path)
    $text = Read-Utf8LfText -Path $Path
    $m = [regex]::Match($text, '(?m)^# LX06-SCRIPT-VERSION: ([^\n]+)$')
    if (-not $m.Success) {
        throw "未找到 # LX06-SCRIPT-VERSION: 头: $Path"
    }
    $ver = $m.Groups[1].Value.Trim()
    # Keep folder-safe characters only
    return ($ver -replace '[^A-Za-z0-9._-]', '_')
}

function Find-LatestOfficialScriptDir {
    param([Parameter(Mandatory = $true)][string]$RepoRoot)
    $releasesDir = Join-Path $RepoRoot 'releases'
    if (-not (Test-Path -LiteralPath $releasesDir -PathType Container)) {
        return $null
    }
    $found = Get-ChildItem -LiteralPath $releasesDir -Recurse -Filter 'online_music_mcp.sh' -ErrorAction SilentlyContinue |
        Where-Object {
            $_.DirectoryName -notmatch '\\(me-scripts|patched(-[^\\]+)?)$' -and
            -not (Select-String -LiteralPath $_.FullName -Pattern '^# LX06-QISHUI-FALLBACK: 1$' -Quiet)
        } |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
    if ($found) { return $found.DirectoryName }
    return $null
}
