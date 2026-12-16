<#
.SYNOPSIS
    Semantic patcher for official LX06 online_music_mcp.sh.
    Injects multi-source toggles (Bilibili / Douyin / Qishui) and native bilibili-pcm Qishui playback
    while preserving official updates and embedded ARM binaries.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$InputPath,

    [Parameter(Mandatory = $true)]
    [string]$OutputPath,

    [string]$ModulePath = (Join-Path $PSScriptRoot 'modules\qishui.sh'),

    [switch]$SkipSyntaxCheck
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. (Join-Path (Split-Path $PSScriptRoot -Parent) 'lib\PatcherCommon.ps1')

$raw = Read-Utf8LfText -Path $InputPath
$qishuiModule = (Read-Utf8LfText -Path $ModulePath).TrimEnd("`n")

# 1. Input sanity & idempotency guards
if ($raw -notmatch '(?m)^# LX06-OFFICIAL-MUSIC: 1$') {
    throw "输入文件不是官方 online_music_mcp.sh（缺少 # LX06-OFFICIAL-MUSIC: 1）: $InputPath"
}
if ($raw -match '(?m)^# LX06-QISHUI-FALLBACK: 1$') {
    throw "输入文件已打过汽水补丁（检测到 # LX06-QISHUI-FALLBACK: 1），请传入官方原版 online_music_mcp.sh。"
}

# 2. Split off embedded binary payload so it is guaranteed untouched
$payloadMarker = "`n# LX06-MUSIC-PAYLOAD-BEGIN`n"
$payloadIdx = $raw.IndexOf($payloadMarker, [System.StringComparison]::Ordinal)
if ($payloadIdx -lt 0) {
    throw "未找到内嵌二进制边界标记 (# LX06-MUSIC-PAYLOAD-BEGIN)，官方脚本结构可能已变化。"
}
$head = $raw.Substring(0, $payloadIdx)
$tail = $raw.Substring($payloadIdx)

# 3. Version header & capability markers
$head = Invoke-ExactReplace -Text $head -HookName 'header.log_name' `
    -Target "# LX06-LOG-NAME: 音乐`n" `
    -Replacement "# LX06-LOG-NAME: 音乐 Plus`n"

$verInfo = Update-ScriptVersionHeader -Text $head -PatchTag 'qishui-pcm'
$head = $verInfo.Text
$origVer = $verInfo.OrigVer
$newVer = $verInfo.NewVer

$head = Invoke-ExactReplace -Text $head -HookName 'header.markers' `
    -Target "# LX06-OFFICIAL-MUSIC-READY: public`n" `
    -Replacement "# LX06-OFFICIAL-MUSIC-READY: public`n# LX06-QISHUI-FALLBACK: 1`n# LX06-MUSIC-MULTI-SOURCE: 1`n"

# 4. Structural Extension JSON update (preserves any new official fields/actions)
$head = Update-Lx06ExtensionJson -Text $head -Transform {
    param($schema)
    $schema.title = '音乐源自选（B站/抖音/汽水）'
    $schema.description = "三源独立开关：①哔哩哔哩（扫码登录，主力推荐）②抖音（登录工具，默认关闭）③汽水音乐（免登录，兜底或单选均可）。基于官方 $origVer，保留防断流续播、24种分类纯歌单、下一首/上一首/单曲循环/停止。【示例】「播放周杰伦的稻香」「播放热门歌曲」「播放儿歌」「下一首」「单曲循环」「停止播放」。"

    $newFields = New-Object System.Collections.ArrayList
    $replacedField = $false
    foreach ($f in @($schema.fields)) {
        if ($f.name -eq 'music_source_priority') {
            $replacedField = $true
            [void]$newFields.Add([ordered]@{ name = 'src_bili'; label = '① 启用 哔哩哔哩（扫码登录，主力推荐）'; type = 'checkbox'; widget = 'switch'; default = 'true' })
            [void]$newFields.Add([ordered]@{ name = 'src_douyin'; label = '② 启用 抖音（登录工具，易风控建议默认关闭）'; type = 'checkbox'; widget = 'switch'; default = 'false' })
            [void]$newFields.Add([ordered]@{ name = 'src_qishui'; label = '③ 启用 汽水音乐（免登录，兜底或单选均可）'; type = 'checkbox'; widget = 'switch'; default = 'true' })
            [void]$newFields.Add([ordered]@{ name = 'source_order'; label = '在线源优先顺序（①②同开时生效）'; type = 'select'; options = @('bili_first', 'douyin_first'); optionLabels = @('哔哩哔哩优先', '抖音优先'); default = 'bili_first' })
        } else {
            [void]$newFields.Add($f)
        }
    }
    if (-not $replacedField) {
        throw '[Hook 失效: extension.fields] 官方配置 JSON 中未找到 music_source_priority 字段。'
    }
    $schema.fields = @($newFields)

    $updatedSave = $false
    foreach ($act in @($schema.actions)) {
        if ($act.id -eq 'save') {
            $newActFields = New-Object System.Collections.ArrayList
            $replacedInSave = $false
            foreach ($fn in @($act.fields)) {
                if ($fn -eq 'music_source_priority') {
                    $replacedInSave = $true
                    foreach ($added in @('src_bili', 'src_douyin', 'src_qishui', 'source_order')) {
                        [void]$newActFields.Add($added)
                    }
                } else {
                    [void]$newActFields.Add($fn)
                }
            }
            if (-not $replacedInSave) {
                throw '[Hook 失效: extension.actions.save] save 动作中未找到 music_source_priority。'
            }
            $act.fields = @($newActFields)
            $updatedSave = $true
        }
    }
    if (-not $updatedSave) {
        throw '[Hook 失效: extension.actions] 未找到 save 动作。'
    }
    return $schema
}

# 5. Multi-source toggle helpers (replacing music_source_priority_mode)
$head = Invoke-ExactReplace -Text $head -HookName 'source.priority_mode' `
    -Target @'
music_source_priority_mode() {
    local saved mode
    saved=$(/usr/lib/lx06/script-settings show "$installed_script" 2>/dev/null) || saved=
    mode=$(get "$saved" '@.values.music_source_priority') || mode=
    case "$mode" in
        bili_first|douyin_first|bili_only|douyin_only) printf '%s\n' "$mode";;
        *) printf '%s\n' bili_first;;
    esac
}
'@ `
    -Replacement @'
# 三源独立勾选读取：src_bili/src_qishui 默认启用，src_douyin 默认关闭（与面板默认值一致）。
music_src_enabled() {
    local saved val
    saved=$(/usr/lib/lx06/script-settings show "$installed_script" 2>/dev/null) || saved=
    val=$(get "$saved" "@.values.$1" 2>/dev/null) || val=
    case "$1" in
        src_douyin)
            case "$val" in true|1) return 0;; *) return 1;; esac;;
        *)
            case "$val" in false|0) return 1;; *) return 0;; esac;;
    esac
}

music_source_has_online() {
    music_src_enabled src_bili || music_src_enabled src_douyin
}

music_source_priority_mode() {
    local saved bili dy order
    saved=$(/usr/lib/lx06/script-settings show "$installed_script" 2>/dev/null) || saved=
    bili=$(get "$saved" '@.values.src_bili' 2>/dev/null) || bili=
    dy=$(get "$saved" '@.values.src_douyin' 2>/dev/null) || dy=
    order=$(get "$saved" '@.values.source_order' 2>/dev/null) || order=
    case "$bili" in false|0) bili=0;; *) bili=1;; esac
    case "$dy" in true|1) dy=1;; *) dy=0;; esac
    case "$order" in douyin_first) ;; *) order=bili_first;; esac
    if [ "$bili" = 1 ] && [ "$dy" = 1 ]; then
        printf '%s\n' "$order"
    elif [ "$bili" = 1 ]; then
        printf '%s\n' bili_only
    elif [ "$dy" = 1 ]; then
        printf '%s\n' douyin_only
    else
        printf '%s\n' bili_only
    fi
}
'@

# 6. WebAdmin status banner appends Qishui enabled state
$head = Invoke-ExactReplace -Text $head -HookName 'webadmin.status_banner' `
    -Target @'
    message="$message ｜ $dy_msg"
    saved=$(/usr/lib/lx06/script-settings show "$installed_script") || return 1
'@ `
    -Replacement @'
    if music_src_enabled src_qishui; then
        message="$message ｜ $dy_msg ｜ 汽水音乐：免登录（已启用）"
    else
        message="$message ｜ $dy_msg ｜ 汽水音乐：免登录（已关闭）"
    fi
    saved=$(/usr/lib/lx06/script-settings show "$installed_script") || return 1
'@

# 7. public_pcm_prepare: recognize qishui:* tracks, resolve CDN URL + exact duration, write curl origin config
$head = Invoke-ExactReplace -Text $head -HookName 'pcm.prepare.detect_and_lookup' `
    -Target @'
    local is_douyin=0
    case "$id" in
        douyin-aac:*) is_douyin=1;;
        *) bili_id "$id" || return 1;;
    esac
    public_pcm_wait_memory || { memory_result=$?; [ "$memory_result" != 3 ] || music_trace pcm-low-memory; return "$memory_result"; }
    chmod 700 "$state_dir" 2>/dev/null || :
    service="lx06-bili-pcm-${dir##*.}"
    deadline=$(uptime_seconds) || return 1
    if [ "$is_douyin" = 1 ]; then
        addresses=$(douyin_lookup_aac_url "${id#douyin-aac:}") || return 1
    else
        addresses=$(public_fresh_source=1 bili_lookup_sources "$id" "$duration" "$((deadline+8))" "$hint_cid") || return "$?"
    fi
    while IFS= read -r address; do
        if [ "$is_douyin" = 1 ]; then
            douyin_cdn_url "$address" || continue
        else
            bili_cdn_url "$address" || continue
        fi
'@ `
    -Replacement @'
    local is_douyin=0 is_qishui=0 qs_info= qs_dur=
    case "$id" in
        douyin-aac:*) is_douyin=1;;
        qishui:*) is_qishui=1;;
        *) bili_id "$id" || return 1;;
    esac
    if [ "$is_qishui" = 1 ] && [ "$probe_seconds" -lt 3 ]; then
        probe_seconds=3
    fi
    public_pcm_wait_memory || { memory_result=$?; [ "$memory_result" != 3 ] || music_trace pcm-low-memory; return "$memory_result"; }
    chmod 700 "$state_dir" 2>/dev/null || :
    service="lx06-bili-pcm-${dir##*.}"
    deadline=$(uptime_seconds) || return 1
    if [ "$is_douyin" = 1 ]; then
        addresses=$(douyin_lookup_aac_url "${id#douyin-aac:}") || return 1
    elif [ "$is_qishui" = 1 ]; then
        qs_info=$(qs_lookup_pcm_info "${id#qishui:}") || return 1
        qs_dur=${qs_info%%"$newline"*}
        addresses=${qs_info#*"$newline"}
        [ "$addresses" != "$qs_info" ] && [ -n "$addresses" ] || return 1
        case "$qs_dur" in
            ''|*[!0-9]*) ;;
            *)
                if [ "$qs_dur" -gt 0 ] && [ "$qs_dur" -le 1080000 ]; then
                    duration=$qs_dur
                fi;;
        esac
    else
        addresses=$(public_fresh_source=1 bili_lookup_sources "$id" "$duration" "$((deadline+8))" "$hint_cid") || return "$?"
    fi
    while IFS= read -r address; do
        if [ "$is_douyin" = 1 ]; then
            douyin_cdn_url "$address" || continue
        elif [ "$is_qishui" = 1 ]; then
            qs_cdn_url "$address" || continue
        else
            bili_cdn_url "$address" || continue
        fi
'@

$head = Invoke-ExactReplace -Text $head -HookName 'pcm.prepare.origin_config' `
    -Target @'
                done <<DY_ALT_EOF
$addresses
DY_ALT_EOF
            else
                printf 'url = "%s"\nreferer = "https://www.bilibili.com/video/%s/"\nuser-agent = "Mozilla/5.0"\n' "$address" "$id" >"$dir/origin" || return 1
'@ `
    -Replacement @'
                done <<DY_ALT_EOF
$addresses
DY_ALT_EOF
            elif [ "$is_qishui" = 1 ]; then
                local qs_cert_line= qs_alt qs_idx=0
                if [ -r /etc/ssl/certs/ca-certificates.crt ]; then
                    qs_cert_line='cacert = "/etc/ssl/certs/ca-certificates.crt"'"$newline"
                fi
                printf 'ipv4\nhttp1.1\nnoproxy = "*"\n%surl = "%s"\nuser-agent = "%s"\n' "$qs_cert_line" "$address" "$QS_UA" >"$dir/origin" || return 1
                rm -f "$dir/origin.1" "$dir/origin.2" 2>/dev/null || :
                while IFS= read -r qs_alt; do
                    [ -n "$qs_alt" ] && [ "$qs_alt" != "$address" ] || continue
                    qs_cdn_url "$qs_alt" || continue
                    qs_idx=$((qs_idx + 1))
                    printf 'ipv4\nhttp1.1\nnoproxy = "*"\n%surl = "%s"\nuser-agent = "%s"\n' "$qs_cert_line" "$qs_alt" "$QS_UA" >"$dir/origin.$qs_idx" || :
                    [ "$qs_idx" -lt 2 ] || break
                done <<QS_ALT_EOF
$addresses
QS_ALT_EOF
            else
                printf 'url = "%s"\nreferer = "https://www.bilibili.com/video/%s/"\nuser-agent = "Mozilla/5.0"\n' "$address" "$id" >"$dir/origin" || return 1
'@

# 8. public_start: allow 汽水音乐:qishui:* and start via public_start_pcm
$head = Invoke-ExactReplace -Text $head -HookName 'public_start.source_case' `
    -Target @'
    case "$source:$url" in
        哔哩哔哩:bilibili:*|抖音:douyin-aac:*) ;;
        *) return 1;;
    esac
'@ `
    -Replacement @'
    case "$source:$url" in
        哔哩哔哩:bilibili:*|抖音:douyin-aac:*|汽水音乐:qishui:*) ;;
        *) return 1;;
    esac
'@

$head = Invoke-ExactReplace -Text $head -HookName 'public_start.pcm_dispatch' `
    -Target @'
    if [ "$source" = 抖音 ] && [ "${url#douyin-aac:}" != "$url" ] && binary=$(public_pcm_binary); then
        public_start_pcm "$row" "$slot" "$url" "$duration" "$binary" ""
        return "$?"
    fi
    [ "$source" = 哔哩哔哩 ] || return 1
'@ `
    -Replacement @'
    if [ "$source" = 抖音 ] && [ "${url#douyin-aac:}" != "$url" ] && binary=$(public_pcm_binary); then
        public_start_pcm "$row" "$slot" "$url" "$duration" "$binary" ""
        return "$?"
    fi
    if [ "$source" = 汽水音乐 ] && [ "${url#qishui:}" != "$url" ] && binary=$(public_pcm_binary); then
        public_start_pcm "$row" "$slot" "$url" "$duration" "$binary" ""
        return "$?"
    fi
    [ "$source" = 哔哩哔哩 ] || return 1
'@

# 9. Queue dedup / catalog merge / on-demand refill / EOF recognition for qishui:*
#    Supports both legacy queue builder (rc136: public_dedup_append_rows + public_catalog_merge)
#    and new on-demand ring queue (rc158+: public_start_next -> music_try_next).
if ($head.Contains('public_dedup_append_rows()') -or $head.Contains('public_catalog_merge()')) {
    $head = Invoke-ExactReplace -Text $head -HookName 'queue.dedup_append_rows' `
        -Target @'
            n = 0; m = 0
        }
        NF >= 6 && $6 == "full" && ($1 ~ /^bilibili:BV/ || $1 ~ /^douyin-aac:[0-9]+$/) {
            r = $1 "\t" $2 "\t" $3 "\t" $4 "\t" $5 "\tfull\t"
'@ `
        -Replacement @'
            n = 0; m = 0
        }
        NF >= 6 && $6 == "full" && ($1 ~ /^bilibili:BV/ || $1 ~ /^douyin-aac:[0-9]+$/ || $1 ~ /^qishui:[0-9]+$/) {
            r = $1 "\t" $2 "\t" $3 "\t" $4 "\t" $5 "\tfull\t"
'@

    $head = Invoke-ExactReplace -Text $head -HookName 'queue.catalog_merge' `
        -Target @'
    case "$tmp" in
        *douyin-aac:*)
            printf '%s\n' "$tmp" | SEED="${queue_shuffle_seed:-0}" awk -F '\t' '
                BEGIN { seed = ENVIRON["SEED"] + 0; if (seed > 0) srand(seed); n = 0 }
                NF >= 6 && $6 == "full" && ($1 ~ /^bilibili:BV/ || $1 ~ /^douyin-aac:[0-9]+$/) {
'@ `
        -Replacement @'
    case "$tmp" in
        *douyin-aac:*|*qishui:*)
            printf '%s\n' "$tmp" | SEED="${queue_shuffle_seed:-0}" awk -F '\t' '
                BEGIN { seed = ENVIRON["SEED"] + 0; if (seed > 0) srand(seed); n = 0 }
                NF >= 6 && $6 == "full" && ($1 ~ /^bilibili:BV/ || $1 ~ /^douyin-aac:[0-9]+$/ || $1 ~ /^qishui:[0-9]+$/) {
'@
} else {
    $head = Invoke-ExactReplace -Text $head -HookName 'queue.start_next_qishui_pool' `
        -Target @'
        next)
            if [ "$mode" != single ]; then
                if [ "$scope" = theme ] && [ -n "$selection" ]; then
                    music_theme_next "$candidate_slot" "$current_index"
                    return $?
                fi
                music_local_next "$candidate_slot" "$current_index"
                return $?
            fi
            next_index=$current_index;;
'@ `
        -Replacement @'
        next)
            if [ "$mode" != single ]; then
                if ! music_source_has_online || case "${current:-}" in qishui:*) true;; *) false;; esac; then
                    if qishui_pool_next "$candidate_slot" "$current_index"; then return 0; else _qs_nr=$?; [ "$_qs_nr" = 1 ] || return "$_qs_nr"; fi
                    music_source_has_online || return 1
                fi
                if [ "$scope" = theme ] && [ -n "$selection" ]; then
                    music_theme_next "$candidate_slot" "$current_index"
                    return $?
                fi
                music_local_next "$candidate_slot" "$current_index"
                return $?
            fi
            next_index=$current_index;;
'@
}

$head = Invoke-ExactReplace -Text $head -HookName 'pcm.pinned_eof' `
    -Target @'
public_pinned_eof() {
    { [ "$1" = 哔哩哔哩 ] || [ "$1" = 抖音 ]; } && [ "$2" -gt 0 ] && [ "$3" -ge "$2" ] &&
        [ "$3" = "$4" ] && [ "$5" -ge 2000 ]
}
'@ `
    -Replacement @'
public_pinned_eof() {
    { [ "$1" = 哔哩哔哩 ] || [ "$1" = 抖音 ] || [ "$1" = 汽水音乐 ]; } && [ "$2" -gt 0 ] && [ "$3" -ge "$2" ] &&
        [ "$3" = "$4" ] && [ "$5" -ge 2000 ]
}
'@

# 10. Inject independent Qishui module right before CLI entry
$head = Invoke-ExactReplace -Text $head -HookName 'module.qishui_inject' `
    -Target "if [ `"`${1:-}`" = --official-music ]; then`n" `
    -Replacement "$qishuiModule`n`nif [ `"`${1:-}`" = --official-music ]; then`n"

# 11. Control hooks for legacy fallback qs_active + main playback / fallback routing
$head = Invoke-ExactReplace -Text $head -HookName 'control.resume' `
    -Target @'
case "$2" in
    resume)
        public_can_set_mode && read -r slot <"$state_dir/public-slot" || error '没有正在播放的哔哩哔哩歌曲。'
'@ `
    -Replacement @'
case "$2" in
    resume)
        if [ -f "$qs_active" ]; then
            qishui_skip replay || error '没有正在播放的汽水歌单。'
            exit 0
        fi
        public_can_set_mode && read -r slot <"$state_dir/public-slot" || error '没有正在播放的哔哩哔哩歌曲。'
'@

$head = Invoke-ExactReplace -Text $head -HookName 'control.skip' `
    -Target @'
    next|previous|replay)
        music_trace "$music_entry-next"
        if [ -f "$state_dir/public-slot" ] && [ -s "$state_dir/public-queue" ] &&
'@ `
    -Replacement @'
    next|previous|replay)
        music_trace "$music_entry-next"
        if [ -f "$qs_active" ]; then
            qishui_skip "$2" || error '没有正在播放的汽水歌单。'
            exit 0
        fi
        if [ -f "$state_dir/public-slot" ] && [ -s "$state_dir/public-queue" ] &&
'@

$head = Invoke-ExactReplace -Text $head -HookName 'control.stop' `
    -Target @'
    stop)
        { read -r _ old_req_pid _ <"$state_dir/play-request"; } 2>/dev/null || old_req_pid=
'@ `
    -Replacement @'
    stop)
        if qishui_stop_active; then exit 0; fi
        rm -f "$qs_queue" "$qs_index" "$qs_active" 2>/dev/null || :
        { read -r _ old_req_pid _ <"$state_dir/play-request"; } 2>/dev/null || old_req_pid=
'@

$head = Invoke-ExactReplace -Text $head -HookName 'control.mode_word' `
    -Target @'
        if mode=$(public_mode_word "$text"); then
            if [ "$mode" != shuffle ] || public_can_set_mode; then public_set_mode "$mode"; exit $?; fi
'@ `
    -Replacement @'
        if mode=$(public_mode_word "$text"); then
            if [ -f "$qs_active" ] && [ "$mode" != shuffle ]; then
                error '汽水音乐暂不支持单曲循环或播放方式切换。'
            fi
            if [ "$mode" != shuffle ] || public_can_set_mode; then public_set_mode "$mode"; exit $?; fi
'@

$head = Invoke-ExactReplace -Text $head -HookName 'play.source_and_fallback' `
    -Target @'
        if auth_msg=$(music_auth_check_prompt) && [ -n "$auth_msg" ]; then
            if [ "$music_entry" = official ]; then
                official_speak_prompt "$auth_msg"
            fi
            error "$auth_msg"
        fi
        if [ "${LX06_MCP_SESSION:-0}" = 1 ]; then
            /bin/wakeup.sh --lx06-music-arm >/dev/null 2>&1 || :
        fi
        trap 'public_kill_search_pool "${active_search_dir:-}"; public_drop_stage' EXIT
        trap 'exit 0' TERM INT
        if play_from_sources; then exit 0
        else
            failure=$?
'@ `
    -Replacement @'
        if ! music_source_has_online && ! music_src_enabled src_qishui; then
            if [ "$music_entry" = official ]; then
                official_speak_prompt '请到管理页面至少勾选一个音乐源。'
            fi
            error '请到管理页面至少勾选一个音乐源。'
        fi
        if music_source_has_online && ! music_src_enabled src_qishui; then
            if auth_msg=$(music_auth_check_prompt) && [ -n "$auth_msg" ]; then
                if [ "$music_entry" = official ]; then
                    official_speak_prompt "$auth_msg"
                fi
                error "$auth_msg"
            fi
        fi
        if [ "${LX06_MCP_SESSION:-0}" = 1 ]; then
            /bin/wakeup.sh --lx06-music-arm >/dev/null 2>&1 || :
        fi
        trap 'public_kill_search_pool "${active_search_dir:-}"; public_drop_stage' EXIT
        trap 'exit 0' TERM INT
        if ! music_source_has_online; then
            if qishui_fallback 1; then exit 0; fi
            if [ "$music_entry" = official ]; then
                official_speak_prompt '抱歉，这首歌暂时放不了，换个歌名再试试。'
            fi
            error '汽水暂时没有可播放的完整版，换个歌名试试。'
        fi
        if play_from_sources; then
            rm -f "$qs_active" 2>/dev/null || :
            exit 0
        else
            failure=$?
            if music_src_enabled src_qishui && qishui_fallback "$failure"; then exit 0; fi
'@

# 12. Re-attach untouched embedded binary payload & write UTF-8 (no BOM) LF output
$finalText = $head + $tail
Write-Utf8LfText -Path $OutputPath -Content $finalText

# 13. Post-write verification
Assert-NoBomNoCr -Path $OutputPath

$written = Read-Utf8LfText -Path $OutputPath
$outPayloadIdx = $written.IndexOf($payloadMarker, [System.StringComparison]::Ordinal)
if ($outPayloadIdx -lt 0 -or $written.Substring($outPayloadIdx) -cne $tail) {
    throw '内嵌二进制载荷校验失败：输出尾段与官方原版不一致！'
}
$syntaxOk = $false
if (-not $SkipSyntaxCheck) {
    $syntaxOk = Test-ShellSyntax -Path $OutputPath
}

$outLen = (Get-Item -LiteralPath $OutputPath).Length
$tailBytes = $script:Utf8NoBom.GetByteCount($tail)
Write-Host "[OK] online_music_mcp.sh: $origVer -> $newVer ($outLen bytes, payload=$tailBytes bytes intact, sh -n=$syntaxOk)"
Write-Host "     Output: $OutputPath"
