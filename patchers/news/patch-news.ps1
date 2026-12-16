<#
.SYNOPSIS
    Semantic patcher for official LX06 news_mcp.sh.
    Injects QWeather + Baidu Qianfan + priority fallback + readiness/test actions ("网络搜索 Plus"),
    dynamically inheriting the official script's embedded binaries and mcp-web-tool SHA256.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$InputPath,

    [Parameter(Mandatory = $true)]
    [string]$OutputPath,

    [string]$ModulePath = (Join-Path $PSScriptRoot 'modules\plus.sh'),

    [switch]$SkipSyntaxCheck
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. (Join-Path (Split-Path $PSScriptRoot -Parent) 'lib\PatcherCommon.ps1')

function Merge-NewsChannelWords {
    param([Parameter(Mandatory = $true)][string]$Words)
    $out = $Words
    if ($out -notmatch '油价') {
        if ($out -match '金价\|') {
            $out = $out -replace '金价\|', '金价|油价|'
        } else {
            throw '[Hook 失效: channel_words.oil] 通道词中未找到「金价|」锚点。'
        }
    }
    if ($out -notmatch '联网搜') {
        if ($out -match '近况\)\.\*\$') {
            $out = $out -replace '近况\)\.\*\$', '近况|搜索|搜一下|联网搜).*$'
        } else {
            throw '[Hook 失效: channel_words.search] 通道词中未找到「近况).*$」锚点。'
        }
    }
    return $out
}

function Get-EmbeddedGzBlock {
    param(
        [Parameter(Mandatory = $true)][string]$Text,
        [Parameter(Mandatory = $true)][string]$FuncName
    )
    $m = [regex]::Match($Text, "(?ms)^$FuncName\(\) \{\n.*?\n\}$")
    if (-not $m.Success) {
        throw "未找到内嵌二进制函数 $FuncName()，官方 news_mcp.sh 结构可能已变化。"
    }
    return $m.Value
}

$raw = Read-Utf8LfText -Path $InputPath
$plusModule = (Read-Utf8LfText -Path $ModulePath).TrimEnd("`n")

# 1. Input sanity & idempotency guards
if ($raw -notmatch '(?m)^# LX06-OFFICIAL-MCP: news$') {
    throw "输入文件不是官方 news_mcp.sh（缺少 # LX06-OFFICIAL-MCP: news）: $InputPath"
}
if ($raw -match '(?m)^# LX06-NEWS-PLUS: 1$' -or $raw -match '(?m)^run_weather_pipeline\(\)') {
    throw "输入文件已打过网络搜索 Plus 补丁，请传入官方原版 news_mcp.sh。"
}

# 2. Capture official embedded binary functions & dynamically extract mcp-web-tool SHA256
$origWebGz = Get-EmbeddedGzBlock -Text $raw -FuncName 'emit_web_gz'
$origCalGz = Get-EmbeddedGzBlock -Text $raw -FuncName 'emit_calendar_gz'

$shaMatches = [regex]::Matches($raw, 'helper_path mcp-web-tool ([0-9a-f]{64}) emit_web_gz')
if ($shaMatches.Count -eq 0) {
    throw '[Hook 失效: helper.web_sha256] 未能在官方 news_mcp.sh 中提取 mcp-web-tool 的 SHA256。'
}
$webToolSha = $shaMatches[0].Groups[1].Value
foreach ($sm in $shaMatches) {
    if ($sm.Groups[1].Value -ne $webToolSha) {
        throw "[Hook 冲突: helper.web_sha256] 官方脚本中出现多个不同的 mcp-web-tool SHA256: $webToolSha vs $($sm.Groups[1].Value)"
    }
}
$plusModuleResolved = $plusModule.Replace('__MCP_WEB_TOOL_SHA256__', $webToolSha)

# 3. Header metadata updates
$text = $raw
$text = Invoke-ExactReplace -Text $text -HookName 'header.log_name' `
    -Target "# LX06-LOG-NAME: 网络搜索`n" `
    -Replacement "# LX06-LOG-NAME: 网络搜索 Plus`n"

$verInfo = Update-ScriptVersionHeader -Text $text -PatchTag 'plus'
$text = $verInfo.Text
$origVer = $verInfo.OrigVer
$newVer = $verInfo.NewVer

$text = Invoke-ExactReplace -Text $text -HookName 'header.plus_marker' `
    -Target "# LX06-OFFICIAL-MCP: news`n" `
    -Replacement "# LX06-OFFICIAL-MCP: news`n# LX06-NEWS-PLUS: 1`n"

$cwMatch = [regex]::Match($text, '(?m)^# LX06-MCP-CHANNEL-WORDS: ([^\n]+)$')
if (-not $cwMatch.Success) {
    throw '[Hook 失效: header.channel_words] 未找到 # LX06-MCP-CHANNEL-WORDS: 行。'
}
$mergedChannelWords = Merge-NewsChannelWords -Words $cwMatch.Groups[1].Value
$text = $text.Substring(0, $cwMatch.Index) + "# LX06-MCP-CHANNEL-WORDS: $mergedChannelWords" + $text.Substring($cwMatch.Index + $cwMatch.Length)

# 4. Structural Extension JSON update (preserves future official fields/actions)
$plusFieldsSpec = @(
    [ordered]@{ name = 'weather_builtin_enabled'; env = 'WEATHER_BUILTIN_ENABLED'; label = '开启内置天气'; type = 'checkbox'; widget = 'switch'; default = 'true' },
    [ordered]@{ name = 'qweather_enabled'; env = 'QWEATHER_ENABLED'; label = '开启和风天气'; type = 'checkbox'; widget = 'switch'; default = 'false' },
    [ordered]@{ name = 'weather_priority'; env = 'WEATHER_PRIORITY'; label = '天气来源优先级'; type = 'select'; default = 'builtin,qweather'; options = @('builtin,qweather', 'qweather,builtin'); optionLabels = @('内置天气优先（失败回退和风）', '和风天气优先（失败回退内置）') },
    [ordered]@{ name = 'qweather_url'; env = 'QWEATHER_URL'; label = '和风天气 API 地址（推荐 7d，兼容 3d）'; type = 'text'; maxBytes = 512; placeholder = 'https://your-host.re.qweatherapi.com/v7/weather/7d?key=你的Key' },
    [ordered]@{ name = 'qweather_default_location'; env = 'QWEATHER_DEFAULT_LOCATION'; label = '和风默认位置（选填，留空自动用天气默认城市）'; type = 'text'; maxBytes = 64; placeholder = '留空即可；也可填经纬度或 LocationID，如 117.199,39.0851' },
    [ordered]@{ name = 'qweather_timeout_ms'; env = 'QWEATHER_TIMEOUT_MS'; label = '和风天气超时（毫秒）'; type = 'number'; min = 1000; max = 20000; step = 500; format = 'integer'; default = '8000'; group = 'advanced' },
    [ordered]@{ name = 'search_builtin_enabled'; env = 'SEARCH_BUILTIN_ENABLED'; label = '开启内置搜索'; type = 'checkbox'; widget = 'switch'; default = 'true' },
    [ordered]@{ name = 'baidu_search_enabled'; env = 'BAIDU_SEARCH_ENABLED'; label = '开启百度千帆搜索'; type = 'checkbox'; widget = 'switch'; default = 'false' },
    [ordered]@{ name = 'search_source_priority'; env = 'SEARCH_PRIORITY'; label = '搜索来源优先级'; type = 'select'; default = 'builtin,baidu'; options = @('builtin,baidu', 'baidu,builtin'); optionLabels = @('内置搜索优先（失败回退百度千帆）', '百度千帆优先（失败回退内置）') },
    [ordered]@{ name = 'baidu_search_url'; env = 'BAIDU_SEARCH_URL'; label = '百度千帆 API 地址'; type = 'text'; maxBytes = 512; default = 'https://qianfan.baidubce.com/v2/ai_search/web_search' },
    [ordered]@{ name = 'baidu_search_api_key'; env = 'BAIDU_SEARCH_API_KEY'; label = '百度千帆 API Key（留空保存保留原值）'; type = 'password'; maxBytes = 512 },
    [ordered]@{ name = 'ax5_search_max_results'; env = 'AX5_SEARCH_MAX_RESULTS'; label = '百度千帆返回条数'; type = 'number'; min = 1; max = 5; step = 1; format = 'integer'; default = '3'; group = 'advanced' },
    [ordered]@{ name = 'ax5_search_timeout_ms'; env = 'AX5_SEARCH_TIMEOUT_MS'; label = '百度千帆超时（毫秒）'; type = 'number'; min = 1000; max = 20000; step = 500; format = 'integer'; default = '8000'; group = 'advanced' }
)
$plusFieldNames = @($plusFieldsSpec | ForEach-Object { $_.name })

$text = Update-Lx06ExtensionJson -Text $text -Transform {
    param($schema)
    $schema.title = '网络搜索 Plus'
    $schema.description = '可查指定日期的天气、新闻、日历和实时行情。支持内置来源与和风天气、百度千帆，可单独开启并设置优先级，高优先级失败时自动回退下一来源。'

    $newFields = New-Object System.Collections.ArrayList
    $inserted = $false
    foreach ($f in @($schema.fields)) {
        if ($f.name -eq 'mcp_channel_words') {
            foreach ($pf in $plusFieldsSpec) { [void]$newFields.Add($pf) }
            $f.default = Merge-NewsChannelWords -Words ([string]$f.default)
            [void]$newFields.Add($f)
            $inserted = $true
        } else {
            [void]$newFields.Add($f)
        }
    }
    if (-not $inserted) {
        throw '[Hook 失效: extension.fields] 官方配置 JSON 中未找到 mcp_channel_words 字段。'
    }
    $schema.fields = @($newFields)

    $conditions = New-Object System.Collections.ArrayList
    if ($schema.PSObject.Properties['conditions'] -and $schema.conditions) {
        foreach ($c in @($schema.conditions)) { [void]$conditions.Add($c) }
    }
    [void]$conditions.Add([ordered]@{ id = 'qweather-on'; source = 'settings.qweather_enabled'; equals = 'true' })
    [void]$conditions.Add([ordered]@{ id = 'baidu-on'; source = 'settings.baidu_search_enabled'; equals = 'true' })

    $visibility = New-Object System.Collections.ArrayList
    if ($schema.PSObject.Properties['visibility'] -and $schema.visibility) {
        foreach ($v in @($schema.visibility)) { [void]$visibility.Add($v) }
    }
    foreach ($t in @('fields.qweather_url', 'fields.qweather_default_location', 'fields.qweather_timeout_ms')) {
        [void]$visibility.Add([ordered]@{ target = $t; conditions = @('qweather-on') })
    }
    foreach ($t in @('fields.baidu_search_url', 'fields.baidu_search_api_key', 'fields.ax5_search_max_results', 'fields.ax5_search_timeout_ms')) {
        [void]$visibility.Add([ordered]@{ target = $t; conditions = @('baidu-on') })
    }

    $newActions = New-Object System.Collections.ArrayList
    $updatedSave = $false
    foreach ($act in @($schema.actions)) {
        if ($act.id -eq 'save') {
            $newActFields = New-Object System.Collections.ArrayList
            $insertedSave = $false
            foreach ($fn in @($act.fields)) {
                if ($fn -eq 'mcp_channel_words') {
                    foreach ($pfn in $plusFieldNames) { [void]$newActFields.Add($pfn) }
                    [void]$newActFields.Add($fn)
                    $insertedSave = $true
                } else {
                    [void]$newActFields.Add($fn)
                }
            }
            if (-not $insertedSave) {
                foreach ($pfn in $plusFieldNames) { [void]$newActFields.Add($pfn) }
            }
            $act.fields = @($newActFields)
            $updatedSave = $true
        }
        [void]$newActions.Add($act)
    }
    if (-not $updatedSave) {
        throw '[Hook 失效: extension.actions] 未找到 save 动作。'
    }
    [void]$newActions.Add([ordered]@{ id = 'test-weather'; label = '测试天气'; fields = @() })
    [void]$newActions.Add([ordered]@{ id = 'test-search'; label = '测试搜索'; fields = @() })

    return [ordered]@{
        version     = $schema.version
        title       = $schema.title
        description = $schema.description
        load        = $schema.load
        fields      = @($schema.fields)
        conditions  = @($conditions)
        visibility  = @($visibility)
        actions     = @($newActions)
    }
}

# 5. Inject independent Plus module right after quote()
$text = Invoke-ExactReplace -Text $text -HookName 'module.plus_inject' `
    -Target "quote() { printf '%s' `"`$1`" | `"`$TOOL`" quote; }`n" `
    -Replacement "quote() { printf '%s' `"`$1`" | `"`$TOOL`" quote; }`n`n$plusModuleResolved`n"

# 6. Enhanced natural-language multi-day forecast parsing in weather_request()
#    Compatible with both rc136 and rc158+ (preserving optional leading wake-word strip line).
$text = Invoke-RegexSingleReplace -Text $text -HookName 'weather_request.forecast_patterns' `
    -Pattern @'
    case "\$query" in\n        \*未来\*\|\*接下来\*\|\*这几天\*\|\*三天\*\|\*一周\*\|\*今天\*明天\*\) day=forecast;;\n        \*后天\*\|\*後天\*\) day=day_after;;\n        \*明天\*\|\*明日\*\) day=tomorrow;;\n        \*\) day=today;;\n    esac\n    city=\$\(printf '%s' "\$query" \| sed -E \\\n(        -e 's/\^\(\(小爱同学\|[^\n]+\)\)\+//' \\\n)?        -e 's/\^\(\(请\|麻烦\|能不能\)\?帮我\|请问\|请\|给我\|告诉我\|我想知道\)\?\(查一下\|查一查\|查查\|查\|查询\|看一下\|看看\|搜索一下\|搜索\|搜一下\|播报\|预报\)\?\(\[\[:space:\]:,\]\|，\|：\)\*//' \\\n        -e 's/\^\(今天\|今日\|明天\|明日\|后天\|後天\|现在\|当地\|本地\|我这里\|我这儿\|未来三天\|未来几天\|未来\|接下来几天\|这几天\)\+//' \\\n        -e 's/\(今天\|今日\|明天\|明日\|后天\|後天\|未来三天\|未来几天\|未来\|接下来几天\|这几天\|现在\|当地\|本地\|我这里\|我这儿\|的\)\*\(天气\.\*\|气温\.\*\|会不会下雨\.\*\|会下雨\.\*\|下不下雨\.\*\|下雨\.\*\|降雨\.\*\|会下雪\.\*\|下雪\.\*\|降雪\.\*\|要不要带伞\.\*\|需要带伞\.\*\|带不带伞\.\*\|需要打伞\.\*\|要打伞\.\*\|打伞\.\*\|带伞\.\*\|降温\.\*\|冷不冷\.\*\|热不热\.\*\|多少度\.\*\|几度\.\*\)\$//' \\\n        -e 's/\^\[\[:space:\]\]\+\|\(\[\[:space:\]\?!\]\|，\|、\|。\|！\|？\)\+\$//g'\)
'@ `
    -Replacement @'
    case "$$query" in
        *未来*|*接下来*|*这几天*|*最近*|*近几天*|*近[0-9一二两三四五六七]天*|*三天*|*五天*|*七天*|*一周*|*今天*明天*) day=forecast;;
        *后天*|*後天*) day=day_after;;
        *明天*|*明日*) day=tomorrow;;
        *) day=today;;
    esac
    city=$$(printf '%s' "$$query" | sed -E \
$1        -e 's/^((请|麻烦|能不能)?帮我|请问|请|给我|告诉我|我想知道)?(查一下|查一查|查查|查|查询|看一下|看看|搜索一下|搜索|搜一下|播报|预报)?([[:space:]:,]|，|：)*//' \
        -e 's/^(今天|今日|明天|明日|后天|後天|现在|当地|本地|我这里|我这儿|(未来|接下来|最近|近)([0-9]+|[一二两三四五六七八九十几]+)(天|日)|(未来|最近|接下来)(一周|几天)|未来|接下来|最近|这几天)+//' \
        -e 's/(今天|今日|明天|明日|后天|後天|(未来|接下来|最近|近)([0-9]+|[一二两三四五六七八九十几]+)(天|日)|(未来|最近|接下来)(一周|几天)|未来|接下来|最近|这几天|现在|当地|本地|我这里|我这儿|的)*(天气.*|气温.*|会不会下雨.*|会下雨.*|下不下雨.*|下雨.*|降雨.*|会下雪.*|下雪.*|降雪.*|要不要带伞.*|需要带伞.*|带不带伞.*|需要打伞.*|要打伞.*|打伞.*|带伞.*|降温.*|冷不冷.*|热不热.*|多少度.*|几度.*)$//' \
        -e 's/^[[:space:]]+|([[:space:]?!]|，|、|。|！|？)+$$//g')
    city=$$(ax5_sanitize_weather_city "$$city")
'@

# 7. Route search() weather & news through priority pipelines
$text = Invoke-RegexSingleReplace -Text $text -HookName 'search.weather_pipeline' `
    -Pattern @'
        weather\)\n            helper=\$\(helper_path mcp-web-tool [0-9a-f]{64} emit_web_gz\) \|\| return 1\n            request=\$\(weather_request "\$query"\) \|\| \{\n                \[ "\$\?" = 2 \] \|\| return 1\n                printf '%s\\n' '\{"code":1,"message":"当前预报只覆盖今天、明天和后天。"\}'\n                return 0\n            \}\n            printf '%s' "\$request" \| query_helper env DB_WEATHER_CITY="\$\{WEATHER_CITY:-北京\}" "\$helper" --weather;;
'@ `
    -Replacement @'
        weather)
            if request=$(weather_request "$query"); then
                run_weather_pipeline weather "$request" "$query" ""
            else
                if [ "$?" = 2 ]; then
                    if is_true "${QWEATHER_ENABLED:-false}" && out=$(weather_via_qweather '{}' "$query" "") && [ -n "$out" ]; then
                        printf '%s\n' "$out"
                        return 0
                    fi
                    printf '%s\n' '{"code":1,"message":"当前预报只覆盖今天、明天和后天（和风天气改为 /v7/weather/7d 可支持未来7天）。"}'
                    return 0
                fi
                return 1
            fi;;
'@

$text = Invoke-RegexSingleReplace -Text $text -HookName 'search.news_pipeline' `
    -Pattern @'
        news\)\n            helper=\$\(helper_path mcp-web-tool [0-9a-f]{64} emit_web_gz\) \|\| return 1\n            quoted=\$\(quote "\$query"\) \|\| return 1\n            printf '\{"query":%s\}' "\$quoted" \| query_helper "\$helper" --news;;
'@ `
    -Replacement @'
        news)
            run_search_pipeline "$query" news;;
'@

# 8. Enhance dated_request() weather stripping & route bottom dispatch (preserving official news topic logic)
$text = Invoke-ExactReplace -Text $text -HookName 'dated_request.weather_strip' `
    -Target @'
                parsed=$(printf '%s' "$text" | sed -E 's/未来一周|未来七天|(下下|上|下|本|这)?(个)?(周|星期|礼拜)(一|二|三|四|五|六|日|天|末|[1-7])?|(大)?前天|大后天|昨日|昨天|昨晚|([0-9]{4}(-|年|\/))?[0-9]{1,2}(-|月|\/)[0-9]{1,2}(日|号)?//g')
                city=$(weather_request "$parsed" | "$TOOL" get city 2>/dev/null || :)
                case "$city" in 出门|外面|这里|我们这里|这边|我这边|我们这边|本地|当地|要不要|要不要出门|会|查询下|下|查询|*出门*|*需要*|*会不会*) city='';; esac
'@ `
    -Replacement @'
                parsed=$(printf '%s' "$text" | sed -E 's/(未来|最近|接下来|近)([0-9]+|[一二两三四五六七八九十几]+)(天|日)|(未来|最近|接下来)(一周|几天)|这几天|(下下|上|下|本|这)?(个)?(周|星期|礼拜)(一|二|三|四|五|六|日|天|末|[1-7])?|(大)?前天|大后天|昨日|昨天|昨晚|([0-9]{4}(-|年|\/))?[0-9]{1,2}(-|月|\/)[0-9]{1,2}(日|号)?//g')
                city=$(weather_request "$parsed" | "$TOOL" get city 2>/dev/null || :)
                city=$(ax5_sanitize_weather_city "$city")
'@

$text = Invoke-RegexSingleReplace -Text $text -HookName 'dated_request.pipeline_dispatch' `
    -Pattern @'
    helper=\$\(helper_path mcp-web-tool [0-9a-f]{64} emit_web_gz\) \|\| return 1\n    printf '%s' "\$raw" \| query_helper env DB_WEATHER_CITY="\$\{WEATHER_CITY:-北京\}" "\$helper" --dated "\$kind" "\$text"
'@ `
    -Replacement @'
    case "$kind" in
        weather)
            run_weather_pipeline dated "$raw" "$text" "$city";;
        news)
            run_search_pipeline "$text" dated_news "$raw";;
        *) return 1;;
    esac
'@

# 9. --mcp-tool: route lookup and headline_query through run_search_pipeline
$text = Invoke-RegexSingleReplace -Text $text -HookName 'mcp_tool.lookup_pipeline' `
    -Pattern @'
        if \[ "\$ai_kind" = search \] && \[ -n "\$terms" \] && \[ "\$\(search_kind "\$query"\)" != weather \]; then\n            helper=\$\(helper_path mcp-web-tool [0-9a-f]{64} emit_web_gz\) \|\| exit 1\n            printf '\{"query":%s\}' "\$\(quote "\$terms"\)" \| query_helper "\$helper" --lookup\n            exit \$\?\n        fi
'@ `
    -Replacement @'
        if [ "$ai_kind" = search ] && [ -n "$terms" ] && [ "$(search_kind "$query")" != weather ]; then
            run_search_pipeline "$terms" lookup || printf '%s\n' '{"code":1,"message":"暂时无法完成搜索，请稍后再试。"}'
            exit 0
        fi
'@

$text = Invoke-ExactReplace -Text $text -HookName 'mcp_tool.headline_pipeline' `
    -Target @'
        if headline_query "$query"; then
            # Already formatted by the verified news helper. Keep the complete
            # bulletin and skip a second model request for rewriting it.
            out=$(search '热点新闻') || out=''
            message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null) || message=''
            case "$message" in
                *热点简报*|*新闻简报*) ;;
                *) message='暂时没有取到今天的热点新闻，请稍后再试。';;
            esac
            printf '{"code":0,"direct":true,"message":%s}\n' "$(quote "$message")"
            exit 0
        fi
'@ `
    -Replacement @'
        if headline_query "$query"; then
            out=$(run_search_pipeline '今天热点新闻' headline) || out=''
            code=$(printf '%s' "$out" | "$TOOL" get code 2>/dev/null) || code=1
            message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null) || message=''
            if [ "$code" != 0 ] || [ -z "$message" ]; then
                message='暂时没有取到今天的热点新闻，请稍后再试。'
            fi
            printf '{"code":0,"direct":true,"message":%s}\n' "$(quote "$message")"
            exit 0
        fi
'@

# 10. --show-readiness, --web-test-weather, --web-test-search, and --web-action hooks
$text = Invoke-ExactReplace -Text $text -HookName 'cli.web_actions_and_tests' `
    -Target @'
    --web-action)
        case "${2:-}" in
            load)
                config=$("$SETTINGS" show "$0") || exit 1
                values=$(printf '%s' "$config" | "$TOOL" get values) || exit 1
                printf '{"message":"已读取网络搜索配置。","values":%s}\n' "$values";;
            save) "$SETTINGS" save "$0";;
            *) exit 2;;
        esac;;
'@ `
    -Replacement @'
    --show-readiness)
        show_readiness;;
    --web-test-weather)
        err_file=$(mktemp /tmp/lx06-test-err.XXXXXX) || err_file=''
        if is_true "${QWEATHER_ENABLED:-false}"; then
            if out=$(AX5_ERR_FILE="$err_file" weather_via_qweather '{}' '今天天气怎么样' '') && [ -n "$out" ]; then
                rm -f "$err_file"
                message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null | "$TOOL" clip 1200) || message='成功'
                printf '{"message":%s}\n' "$(quote "天气测试：[和风天气] ${message}")"
                exit 0
            fi
            err_detail=$(cat "$err_file" 2>/dev/null || :)
            rm -f "$err_file"
            [ -n "$err_detail" ] || err_detail='请检查和风天气配置或网络连接'
            if is_true "${WEATHER_BUILTIN_ENABLED:-true}" && weather_via_builtin dated '{}' '今天天气怎么样' >/dev/null 2>&1; then
                printf '{"message":%s}\n' "$(quote "天气测试：和风天气失败（${err_detail}）；内置天气回退可用。")"
            else
                printf '{"message":%s}\n' "$(quote "天气测试：和风天气失败（${err_detail}）。")"
            fi
            exit 1
        elif is_true "${WEATHER_BUILTIN_ENABLED:-true}"; then
            rm -f "$err_file"
            out=$(weather_via_builtin dated '{}' '今天天气怎么样') || out='{"code":1,"message":"内置天气查询失败，请检查网络连接。"}'
            code=$(printf '%s' "$out" | "$TOOL" get code 2>/dev/null) || code=1
            message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null | "$TOOL" clip 1200) || message='天气测试失败。'
            printf '{"message":%s}\n' "$(quote "天气测试：[内置天气] ${message}")"
            [ "$code" = 0 ] || exit 1
        else
            rm -f "$err_file"
            printf '{"message":%s}\n' "$(quote "天气测试：天气查询来源均已关闭，请在配置中开启至少一个来源。")"
            exit 1
        fi;;
    --web-test-search)
        err_file=$(mktemp /tmp/lx06-test-err.XXXXXX) || err_file=''
        if is_true "${BAIDU_SEARCH_ENABLED:-false}"; then
            if out=$(AX5_ERR_FILE="$err_file" search_via_baidu '今天有什么热点新闻' news) && [ -n "$out" ]; then
                rm -f "$err_file"
                message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null | "$TOOL" clip 1200) || message='成功'
                printf '{"message":%s}\n' "$(quote "搜索测试：[百度千帆] ${message}")"
                exit 0
            fi
            err_detail=$(cat "$err_file" 2>/dev/null || :)
            rm -f "$err_file"
            [ -n "$err_detail" ] || err_detail='请检查百度千帆配置或网络连接'
            if is_true "${SEARCH_BUILTIN_ENABLED:-true}" && search_via_builtin '今天有什么热点新闻' news '{}' >/dev/null 2>&1; then
                printf '{"message":%s}\n' "$(quote "搜索测试：百度千帆失败（${err_detail}）；内置搜索回退可用。")"
            else
                printf '{"message":%s}\n' "$(quote "搜索测试：百度千帆失败（${err_detail}）。")"
            fi
            exit 1
        elif is_true "${SEARCH_BUILTIN_ENABLED:-true}"; then
            rm -f "$err_file"
            out=$(search_via_builtin '今天有什么热点新闻' news '{}') || out='{"code":1,"message":"内置搜索失败，请检查网络连接。"}'
            code=$(printf '%s' "$out" | "$TOOL" get code 2>/dev/null) || code=1
            message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null | "$TOOL" clip 1200) || message='搜索测试失败。'
            printf '{"message":%s}\n' "$(quote "搜索测试：[内置搜索] ${message}")"
            [ "$code" = 0 ] || exit 1
        else
            rm -f "$err_file"
            printf '{"message":%s}\n' "$(quote "搜索测试：搜索来源均已关闭，请在配置中开启至少一个来源。")"
            exit 1
        fi;;
    --web-action)
        case "${2:-}" in
            load)
                config=$("$SETTINGS" show "$0") || exit 1
                values=$(printf '%s' "$config" | "$TOOL" get values) || exit 1
                if status=$("$SETTINGS" run "$0" /bin/sh "$0" --configured --show-readiness 2>/dev/null) &&
                   case "$status" in '{"message":'*'}') true;; *) false;; esac; then
                    printf '{"values":%s,%s\n' "$values" "${status#\{}"
                else
                    printf '{"message":"已读取网络搜索配置。","values":%s}\n' "$values"
                fi;;
            save) "$SETTINGS" save "$0";;
            test-weather)
                exec "$SETTINGS" run "$0" /bin/sh "$0" --configured --web-test-weather;;
            test-search)
                exec "$SETTINGS" run "$0" /bin/sh "$0" --configured --web-test-search;;
            *) exit 2;;
        esac;;
'@

# 11. Write output & run post-write integrity verification
Write-Utf8LfText -Path $OutputPath -Content $text
Assert-NoBomNoCr -Path $OutputPath

$written = Read-Utf8LfText -Path $OutputPath
if ((Get-EmbeddedGzBlock -Text $written -FuncName 'emit_web_gz') -cne $origWebGz) {
    throw '内嵌二进制校验失败：emit_web_gz() 与官方原版不一致！'
}
if ((Get-EmbeddedGzBlock -Text $written -FuncName 'emit_calendar_gz') -cne $origCalGz) {
    throw '内嵌二进制校验失败：emit_calendar_gz() 与官方原版不一致！'
}
if ($written.Contains('__MCP_WEB_TOOL_SHA256__')) {
    throw '占位符校验失败：输出中仍残留 __MCP_WEB_TOOL_SHA256__！'
}

$syntaxOk = $false
if (-not $SkipSyntaxCheck) {
    $syntaxOk = Test-ShellSyntax -Path $OutputPath
}

$outLen = (Get-Item -LiteralPath $OutputPath).Length
Write-Host "[OK] news_mcp.sh: $origVer -> $newVer ($outLen bytes, web_sha256=$($webToolSha.Substring(0,12))..., binaries intact, sh -n=$syntaxOk)"
Write-Host "     Output: $OutputPath"
