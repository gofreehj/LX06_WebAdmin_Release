# ============================================================================
# 网络搜索 Plus 增强模块（独立模块：patchers/news/modules/plus.sh）
#   支持和风天气 + 百度千帆搜索 + 多源优先级与自动回退 + 配置页状态与在线测试。
#   __MCP_WEB_TOOL_SHA256__ 由 patch-news.ps1 在构建时自动替换为官方新版哈希。
# ============================================================================
is_true() {
    case "${1:-}" in true|1|yes|on) return 0;; *) return 1;; esac
}

ax5_log() {
    local log_dir=/tmp/lx06-keeper-logs log size ts
    log=$log_dir/news_mcp.sh.log
    ts=$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || :)
    (
        mkdir -m 700 "$log_dir" 2>/dev/null || :
        [ -d "$log_dir" ] && [ -O "$log_dir" ] && [ ! -L "$log_dir" ] || exit 0
        [ ! -L "$log" ] || exit 0
        if [ -e "$log" ]; then
            [ -f "$log" ] && [ -O "$log" ] || exit 0
            size=$(wc -c <"$log" 2>/dev/null) || size=0
            [ "$size" -le 60000 ] || mv -f "$log" "$log.1" || exit 0
        fi
        printf '%s [信息] %s\n' "$ts" "$*" >>"$log"
    ) 2>/dev/null || :
}

ax5_set_err() {
    if [ -n "${AX5_ERR_FILE:-}" ]; then
        printf '%s' "$*" >"$AX5_ERR_FILE" 2>/dev/null || :
    fi
}

ms_to_max_sec() {
    local ms=${1:-8000} sec
    case "$ms" in ''|*[!0-9]*) ms=8000;; esac
    sec=$(((ms + 999) / 1000))
    [ "$sec" -ge 3 ] || sec=3
    [ "$sec" -le 20 ] || sec=20
    printf '%s' "$sec"
}

ms_to_conn_sec() {
    local max_sec=$1 conn
    conn=$max_sec
    [ "$conn" -le 8 ] || conn=8
    printf '%s' "$conn"
}

ax5_cache_dir() {
    local root=/tmp/lx06-network-search dir
    mkdir -m 700 "$root" 2>/dev/null || :
    [ -d "$root" ] && [ -O "$root" ] && [ ! -L "$root" ] || return 1
    dir=$root/ax5-cache
    mkdir -m 700 "$dir" 2>/dev/null || :
    [ -d "$dir" ] && [ -O "$dir" ] && [ ! -L "$dir" ] || return 1
    printf '%s' "$dir"
}

ax5_cache_key() {
    printf '%s' "$1" | sha256sum | cut -d ' ' -f 1
}

ax5_cache_get() {
    local name=$1 ttl=${2:-600} dir file ts now
    dir=$(ax5_cache_dir) || return 1
    file=$dir/$name
    [ -f "$file" ] && [ -O "$file" ] && [ ! -L "$file" ] || return 1
    IFS= read -r ts <"$file" || return 1
    case "$ts" in ''|*[!0-9]*) return 1;; esac
    now=$(date +%s) || return 1
    [ $((now - ts)) -le "$ttl" ] || return 1
    sed '1d' "$file"
}

ax5_cache_put() {
    local name=$1 dir now tmp
    dir=$(ax5_cache_dir) || return 1
    now=$(date +%s) || return 1
    tmp=$(mktemp "$dir/.cache.XXXXXX") || return 1
    {
        printf '%s\n' "$now"
        cat
    } >"$tmp" && chmod 600 "$tmp" && mv -f "$tmp" "$dir/$name" || { rm -f "$tmp"; return 1; }
}

ax5_clean_text() {
    printf '%s' "$1" | tr '\r\n\t' '   ' | sed -E 's/[[:space:]]+/ /g; s/^ //; s/ $//'
}

ax5_write_auth_cfg() {
    local cfg_file=$1 api_key=$2 cleaned escaped
    cleaned=$(printf '%s' "$api_key" | tr -d '\r\n' | sed -E 's/^[[:space:]]+//; s/[[:space:]]+$//; s/^[Bb][Ee][Aa][Rr][Ee][Rr][[:space:]]+//')
    escaped=$(printf '%s' "$cleaned" | sed 's/\\/\\\\/g; s/"/\\"/g')
    umask 077
    {
        printf 'header = "Authorization: Bearer %s"\n' "$escaped"
        printf 'header = "Content-Type: application/json"\n'
        printf 'header = "Expect:"\n'
    } >"$cfg_file"
}

ax5_sanitize_weather_city() {
    local c=${1:-}
    c=$(printf '%s' "$c" | sed -E \
        -e 's/^([[:space:],，、。！？!?：:]|我在呢|在呢|小爱同学|小爱|你好|您好|哎|诶|嗯|对了|顺便|那个)+//' \
        -e 's/^((请|麻烦|能不能|可以)?(帮我|给我|为我)|请问|请|麻烦|给我|帮我|告诉我|我想知道|帮忙)+//' \
        -e 's/^(查询一下|查一下|查一查|查下子|查下|查查|查询|查|看一下|看下子|看下|看看|看|搜一下|搜索一下|搜索|搜下|搜|说一下|说下子|说下|说说|说|讲一下|讲下子|讲下|讲讲|讲|报一下|报下|播报一下|播报|预报|问一下|问下|问问)+//' \
        -e 's/^([[:space:],，、。！？!?：:]|的|一下|下子|一下下)+//' \
        -e 's/([[:space:],，、。！？!?：:]|的)+$//')
    case "$c" in
        ''|出门|外面|这里|这儿|我们这里|这边|我这边|我们这边|本地|当地|要不要|要不要出门|会|查询下|下|查询|\
        *出门*|*需要*|*会不会*|*[0-9]*|*最近*|*未来*|*几天*|*一周*|*接下来*|\
        *请*|*说*|*讲*|*问*|*查*|*看*|*帮*|*呢*|*吗*|*吧*|*啊*|*呀*|*我*|*你*|*下子*|*一下*|*怎么*|*什么*|*多少*|*告诉*|*知道*|*播报*|*预报*|*天气*|*气温*)
            printf ''
            return 0;;
    esac
    if [ "$(printf '%s' "$c" | wc -c)" -gt 24 ]; then
        printf ''
        return 0
    fi
    printf '%s' "$c"
}

qweather_resolve_location() {
    local city=$1 qurl=$2 def_city def_loc origin geo_origin key cache_name cached work max_sec conn_sec loc_id code
    def_city=${WEATHER_CITY:-北京}
    def_loc=${QWEATHER_DEFAULT_LOCATION:-}
    if [ -z "$city" ] || [ "$city" = "$def_city" ]; then
        if [ -n "$def_loc" ]; then
            case "$def_loc" in
                [0-9]*,[0-9]*|[0-9][0-9][0-9][0-9][0-9]*)
                    printf '%s' "$def_loc"
                    return 0;;
                *)
                    city=$def_loc;;
            esac
        else
            city=$def_city
        fi
    fi
    case "$city" in
        [0-9]*,[0-9]*|[0-9][0-9][0-9][0-9][0-9]*)
            printf '%s' "$city"
            return 0;;
    esac
    origin=$(printf '%s' "$qurl" | sed -nE 's|^(https?://[^/?]+).*|\1|p')
    key=$(printf '%s' "$qurl" | sed -nE 's/^.*[?&]key=([^&]+).*$/\1/p')
    [ -n "$origin" ] && [ -n "$key" ] || return 1
    case "$origin" in
        https://devapi.qweather.com|https://api.qweather.com) geo_origin='https://geoapi.qweather.com';;
        *) geo_origin=$origin;;
    esac
    cache_name="geo_$(ax5_cache_key "$geo_origin|$city")"
    if cached=$(ax5_cache_get "$cache_name" 604800) && [ -n "$cached" ]; then
        printf '%s' "$cached"
        return 0
    fi
    [ "${LX06_WEATHER_CACHE_ONLY:-0}" != 1 ] || return 1
    work=$(mktemp -d /tmp/lx06-qwgeo.XXXXXX) || return 1
    max_sec=$(ms_to_max_sec "${QWEATHER_TIMEOUT_MS:-5000}")
    conn_sec=$(ms_to_conn_sec "$max_sec")
    if ! curl -4 -q -fsS -G --connect-timeout "$conn_sec" --max-time "$max_sec" --max-filesize 65536 \
        -H 'Accept-Encoding: gzip' \
        --data-urlencode "location=$city" \
        -o "$work/raw" \
        "$geo_origin/geo/v2/city/lookup?key=$key" 2>/dev/null; then
        rm -rf "$work"
        return 1
    fi
    gzip -dc "$work/raw" >"$work/json" 2>/dev/null || cp "$work/raw" "$work/json"
    code=$(jsonfilter -i "$work/json" -e '@.code' 2>/dev/null || :)
    loc_id=$(jsonfilter -i "$work/json" -e '@.location[0].id' 2>/dev/null || :)
    rm -rf "$work"
    [ "$code" = 200 ] && [ -n "$loc_id" ] || return 1
    printf '%s' "$loc_id" | ax5_cache_put "$cache_name" || :
    printf '%s' "$loc_id"
}

qweather_date_label() {
    local fx=$1 d0=$2 d1=$3 d2=$4 d3=$5 md m d
    case "$fx" in
        "$d0") printf '今天';;
        "$d1") printf '明天';;
        "$d2") printf '后天';;
        "$d3") printf '大后天';;
        ????-??-??)
            md=${fx#????-}
            m=${md%-*}
            d=${md#*-}
            printf '%s月%s日' "${m#0}" "${d#0}";;
        *) printf '%s ' "$fx";;
    esac
}

qweather_days_cn() {
    case "${1:-3}" in
        1) printf '一';;
        2) printf '两';;
        3) printf '三';;
        4) printf '四';;
        5) printf '五';;
        6) printf '六';;
        7) printf '七';;
        *) printf '%s' "$1";;
    esac
}

qweather_infer_request_span() {
    local text=$1 now=${2:-} stamp offset target
    case "$text" in
        *昨天*|*昨日*|*前天*) return 1;;
    esac
    case "$text" in
        *[0-9]月[0-9]*|*[0-9]-[0-9]*-[0-9]*|*[0-9]/[0-9]*/[0-9]*)
            stamp=$(printf '%s' "$text" | sed -nE 's/年|月|\//-/g; s/.*([0-9]{4})-0?([0-9]{1,2})-0?([0-9]{1,2})(日|号)?.*/\1-\2-\3/p')
            [ -n "$stamp" ] || stamp=$(printf '%s' "$text" | sed -nE 's/^[^0-9]*0?([0-9]{1,2})月0?([0-9]{1,2})(日|号)?.*/\1-\2/p')
            [ -n "$now" ] || now=$(date +%s) || return 1
            target=''
            for offset in 0 1 2 3 4 5 6; do
                set -- $(date -d "@$((now + offset * 86400))" '+%Y %m %d')
                case "$stamp" in
                    "$1-${2#0}-${3#0}"|"${2#0}-${3#0}")
                        target="$1-$2-$3"
                        break;;
                esac
            done
            [ -n "$target" ] || return 1
            printf 'range %s %s' "$target" "$target"
            return 0;;
    esac
    case "$text" in
        *大后天*) printf 'day_offset 3'; return 0;;
        *七天*|*7天*|*七日*|*7日*|*一周*|*一星期*) printf 'forecast 7'; return 0;;
        *六天*|*6天*|*六日*|*6日*) printf 'forecast 6'; return 0;;
        *五天*|*5天*|*五日*|*5日*) printf 'forecast 5'; return 0;;
        *四天*|*4天*|*四日*|*4日*) printf 'forecast 4'; return 0;;
        *未来*|*接下来*|*这几天*|*最近*|*近几天*|*近[0-9一二两三]天*|*三天*|*3天*|*三日*|*3日*|*今天*明天*) printf 'forecast 3'; return 0;;
        *后天*|*後天*) printf 'day_after 2'; return 0;;
        *明天*|*明日*) printf 'tomorrow 1'; return 0;;
        *) printf 'today 0'; return 0;;
    esac
}

qweather_day_entry() {
    local json_file=$1 idx=$2 label=$3 brief=${4:-0}
    local tday tnight tmin tmax wdir wscale hum cond part
    tday=$(jsonfilter -i "$json_file" -e "@.daily[$idx].textDay" 2>/dev/null || :)
    tnight=$(jsonfilter -i "$json_file" -e "@.daily[$idx].textNight" 2>/dev/null || :)
    tmin=$(jsonfilter -i "$json_file" -e "@.daily[$idx].tempMin" 2>/dev/null || :)
    tmax=$(jsonfilter -i "$json_file" -e "@.daily[$idx].tempMax" 2>/dev/null || :)
    wdir=$(jsonfilter -i "$json_file" -e "@.daily[$idx].windDirDay" 2>/dev/null || :)
    wscale=$(jsonfilter -i "$json_file" -e "@.daily[$idx].windScaleDay" 2>/dev/null || :)
    hum=$(jsonfilter -i "$json_file" -e "@.daily[$idx].humidity" 2>/dev/null || :)
    [ -n "$tday" ] && [ -n "$tmin" ] && [ -n "$tmax" ] || return 1
    if [ -n "$tnight" ] && [ "$tday" != "$tnight" ]; then
        cond="${tday}转${tnight}"
    else
        cond=$tday
    fi
    part="${label}${cond}，${tmin}到${tmax}度"
    if [ "$brief" != 1 ]; then
        if [ -n "$wdir" ] && [ -n "$wscale" ]; then
            part="${part}，${wdir}${wscale}级"
        elif [ -n "$wdir" ]; then
            part="${part}，${wdir}"
        fi
        if [ -n "$hum" ]; then
            part="${part}，湿度${hum}%"
        fi
    fi
    printf '%s' "$part"
}

weather_via_qweather() {
    local raw=$1 text=$2 city_hint=$3
    local qurl req req_day req_arg req_city start_date end_date city_label loc cache_name ttl span stripped
    local work max_sec conn_sec sep url curl_rc http_code err_msg code now d0 d1 d2 d3 idx fx lbl matched part msg s_num e_num fx_num got days_cn
    is_true "${QWEATHER_ENABLED:-false}" || return 1
    qurl=${QWEATHER_URL:-}
    [ -n "$qurl" ] || { ax5_set_err "未配置和风天气 API 地址"; return 1; }
    case "$qurl" in https://?*|http://?*) ;; *) ax5_set_err "和风天气 API 地址格式无效"; return 1;; esac

    start_date=''
    end_date=''
    case "$raw" in
        '{'*)
            start_date=$(printf '%s' "$raw" | "$TOOL" get start_date 2>/dev/null || :)
            end_date=$(printf '%s' "$raw" | "$TOOL" get end_date 2>/dev/null || :);;
    esac
    req_day=today
    req_arg=0
    req_city=$city_hint
    if [ -n "$start_date" ]; then
        [ -n "$end_date" ] || end_date=$start_date
        req_day=range
    else
        span=$(qweather_infer_request_span "$text") || return 1
        set -- $span
        req_day=$1
        req_arg=${2:-0}
        if [ "$req_day" = range ]; then
            start_date=$2
            end_date=${3:-$2}
        fi
        if [ -z "$req_city" ]; then
            stripped=$(printf '%s' "$text" | sed -E 's/(大)?后天|大前天|([0-9]{4}(-|年|\/))?[0-9]{1,2}(-|月|\/)[0-9]{1,2}(日|号)?//g')
            if req=$(weather_request "$stripped" 2>/dev/null); then
                req_city=$(printf '%s' "$req" | "$TOOL" get city 2>/dev/null || :)
            fi
        fi
    fi
    req_city=$(ax5_sanitize_weather_city "$req_city")
    city_label=${req_city:-${WEATHER_CITY:-北京}}

    loc=$(qweather_resolve_location "$req_city" "$qurl") || {
        ax5_set_err "未能解析位置（${city_label}）"
        ax5_log "和风天气：未能解析位置（${city_label}），尝试回退下一来源"
        return 1
    }
    cache_name="qw_$(ax5_cache_key "$qurl|$loc")"
    ttl=${WEATHER_CACHE_SECONDS:-${NETWORK_CACHE_SECONDS:-600}}
    work=$(mktemp -d /tmp/lx06-qw.XXXXXX) || return 1
    if ax5_cache_get "$cache_name" "$ttl" >"$work/json" 2>/dev/null && [ -s "$work/json" ]; then
        ax5_log "天气缓存命中：和风天气（${city_label}）"
    else
        if [ "${LX06_WEATHER_CACHE_ONLY:-0}" = 1 ]; then
            rm -rf "$work"
            return 1
        fi
        case "$qurl" in *\?*) sep='&';; *) sep='?';; esac
        url="${qurl}${sep}location=${loc}"
        max_sec=$(ms_to_max_sec "${QWEATHER_TIMEOUT_MS:-8000}")
        conn_sec=$(ms_to_conn_sec "$max_sec")
        curl_rc=0
        http_code=$(curl -4 -q -sS --connect-timeout "$conn_sec" --max-time "$max_sec" --max-filesize 262144 \
            -H 'Accept-Encoding: gzip' \
            -o "$work/raw" -w '%{http_code}' "$url" 2>"$work/err") || curl_rc=$?
        if [ "$curl_rc" -ne 0 ] || [ "$http_code" != 200 ]; then
            err_msg=$(cat "$work/err" 2>/dev/null || :)
            err_msg=$(ax5_clean_text "$err_msg" | "$TOOL" clip 120)
            ax5_set_err "rc=${curl_rc} http=${http_code:-000}${err_msg:+ ${err_msg}}"
            ax5_log "和风天气请求失败（${city_label}，rc=${curl_rc} http=${http_code:-000}${err_msg:+ ${err_msg}}），尝试回退下一来源"
            rm -rf "$work"
            return 1
        fi
        gzip -dc "$work/raw" >"$work/json" 2>/dev/null || cp "$work/raw" "$work/json"
        code=$(jsonfilter -i "$work/json" -e '@.code' 2>/dev/null || :)
        if [ "$code" != 200 ]; then
            ax5_set_err "接口返回异常 code=${code:-unknown}"
            ax5_log "和风天气返回异常 code=${code:-unknown}，尝试回退下一来源"
            rm -rf "$work"
            return 1
        fi
        ax5_cache_put "$cache_name" <"$work/json" || :
        ax5_log "天气请求成功：和风天气（${city_label}）"
    fi

    now=$(date +%s) || { rm -rf "$work"; return 1; }
    d0=$(date -d "@$now" +%F 2>/dev/null || date +%F)
    d1=$(date -d "@$((now + 86400))" +%F 2>/dev/null || :)
    d2=$(date -d "@$((now + 172800))" +%F 2>/dev/null || :)
    d3=$(date -d "@$((now + 259200))" +%F 2>/dev/null || :)
    msg=''
    case "$req_day" in
        today)
            part=$(qweather_day_entry "$work/json" 0 "今天" 0) || { rm -rf "$work"; return 1; }
            msg="${city_label}${part}。";;
        tomorrow)
            part=$(qweather_day_entry "$work/json" 1 "明天" 0) || { rm -rf "$work"; return 1; }
            msg="${city_label}${part}。";;
        day_after)
            part=$(qweather_day_entry "$work/json" 2 "后天" 0) || { rm -rf "$work"; return 1; }
            msg="${city_label}${part}。";;
        day_offset)
            fx=$(jsonfilter -i "$work/json" -e "@.daily[$req_arg].fxDate" 2>/dev/null || :)
            [ -n "$fx" ] || { ax5_log "和风天气：当前接口未包含第$((req_arg + 1))天预报（如需7天请将API路径改为 /v7/weather/7d），尝试回退下一来源"; rm -rf "$work"; return 1; }
            lbl=$(qweather_date_label "$fx" "$d0" "$d1" "$d2" "$d3")
            part=$(qweather_day_entry "$work/json" "$req_arg" "$lbl" 0) || { rm -rf "$work"; return 1; }
            msg="${city_label}${part}。";;
        forecast)
            case "$req_arg" in [1-7]) ;; *) req_arg=3;; esac
            got=0
            idx=0
            while [ "$idx" -lt "$req_arg" ]; do
                fx=$(jsonfilter -i "$work/json" -e "@.daily[$idx].fxDate" 2>/dev/null || :)
                [ -n "$fx" ] || break
                lbl=$(qweather_date_label "$fx" "$d0" "$d1" "$d2" "$d3")
                part=$(qweather_day_entry "$work/json" "$idx" "$lbl" 1) || { idx=$((idx + 1)); continue; }
                if [ -n "$msg" ]; then msg="${msg}；${part}"; else msg=$part; fi
                got=$((got + 1))
                idx=$((idx + 1))
            done
            if [ "$got" -eq 0 ]; then rm -rf "$work"; return 1; fi
            if [ "$got" -lt "$req_arg" ]; then
                ax5_log "和风天气：请求${req_arg}天预报，当前接口返回${got}天（如需7天请将API路径改为 /v7/weather/7d）"
            fi
            days_cn=$(qweather_days_cn "$got")
            msg="${city_label}未来${days_cn}天天气：${msg}。";;
        range)
            matched=0
            s_num=$(printf '%s' "$start_date" | tr -d '-')
            e_num=$(printf '%s' "$end_date" | tr -d '-')
            case "$s_num:$e_num" in
                *[!0-9:]*|:*) rm -rf "$work"; return 1;;
            esac
            for idx in 0 1 2 3 4 5 6; do
                fx=$(jsonfilter -i "$work/json" -e "@.daily[$idx].fxDate" 2>/dev/null || :)
                [ -n "$fx" ] || break
                fx_num=$(printf '%s' "$fx" | tr -d '-')
                case "$fx_num" in ''|*[!0-9]*) continue;; esac
                if [ "$fx_num" -ge "$s_num" ] && [ "$fx_num" -le "$e_num" ]; then
                    lbl=$(qweather_date_label "$fx" "$d0" "$d1" "$d2" "$d3")
                    if [ "$start_date" = "$end_date" ]; then
                        part=$(qweather_day_entry "$work/json" "$idx" "$lbl" 0) || continue
                        msg="${city_label}${part}。"
                    else
                        part=$(qweather_day_entry "$work/json" "$idx" "$lbl" 1) || continue
                        if [ -n "$msg" ]; then msg="${msg}；${part}"; else msg="${city_label}${part}"; fi
                    fi
                    matched=$((matched + 1))
                fi
            done
            [ "$matched" -gt 0 ] || { ax5_log "和风天气：未覆盖日期 ${start_date}..${end_date}，尝试回退下一来源"; rm -rf "$work"; return 1; }
            if [ "$start_date" != "$end_date" ]; then msg="${msg}。"; fi;;
    esac
    rm -rf "$work"
    [ -n "$msg" ] || return 1
    printf '{"code":0,"direct":true,"message":%s}\n' "$(quote "$msg")"
}

weather_via_builtin() {
    local mode=$1 raw=$2 text=$3 helper out code
    is_true "${WEATHER_BUILTIN_ENABLED:-true}" || return 1
    helper=$(helper_path mcp-web-tool __MCP_WEB_TOOL_SHA256__ emit_web_gz) || return 1
    if [ "$mode" = dated ]; then
        out=$(printf '%s' "$raw" | query_helper env DB_WEATHER_CITY="${WEATHER_CITY:-北京}" "$helper" --dated weather "$text") || return 1
    else
        out=$(printf '%s' "$raw" | query_helper env DB_WEATHER_CITY="${WEATHER_CITY:-北京}" "$helper" --weather) || return 1
    fi
    [ -n "$out" ] || return 1
    code=$(printf '%s' "$out" | "$TOOL" get code 2>/dev/null || :)
    [ "$code" = 0 ] || return 1
    ax5_log "天气命中：内置（${mode}）"
    printf '%s\n' "$out"
}

run_weather_pipeline() {
    local mode=$1 raw=$2 text=$3 city_hint=${4:-} order item any_enabled=0 out
    order=${WEATHER_PRIORITY:-builtin,qweather}
    ax5_log "收到天气请求（${mode}，优先级=${order}）：${text}"
    while [ -n "$order" ]; do
        item=${order%%,*}
        if [ "$order" = "$item" ]; then order=; else order=${order#*,}; fi
        case "$item" in
            qweather)
                if is_true "${QWEATHER_ENABLED:-false}"; then
                    any_enabled=1
                    if out=$(weather_via_qweather "$raw" "$text" "$city_hint") && [ -n "$out" ]; then
                        printf '%s\n' "$out"
                        return 0
                    fi
                fi;;
            builtin)
                if is_true "${WEATHER_BUILTIN_ENABLED:-true}"; then
                    any_enabled=1
                    if out=$(weather_via_builtin "$mode" "$raw" "$text") && [ -n "$out" ]; then
                        printf '%s\n' "$out"
                        return 0
                    fi
                fi;;
        esac
    done
    if [ "$any_enabled" = 0 ]; then
        printf '%s\n' '{"code":1,"message":"天气查询来源均已关闭，请在扩展配置中开启至少一个天气来源。"}'
        return 0
    fi
    return 1
}

search_infer_time_range() {
    case "$1" in
        *今天*|*今日*|*刚才*|*刚刚*|*实时*|*最新*|*热点*|*头条*) printf 'day';;
        *本周*|*这周*|*最近*|*近期*|*一周*) printf 'week';;
        *本月*|*这个月*|*一个月*) printf 'month';;
        *今年*|*一年*) printf 'year';;
        *) printf '';;
    esac
}

search_max_results() {
    local n=${AX5_SEARCH_MAX_RESULTS:-3}
    case "$n" in ''|*[!0-9]*) n=3;; esac
    [ "$n" -ge 1 ] || n=1
    [ "$n" -le 5 ] || n=5
    printf '%s' "$n"
}

search_via_baidu() {
    local query=$1 mode=${2:-news}
    local api_key url top_k tr recency_frag q_json body work max_sec conn_sec curl_rc http_meta http_code http_timing err_msg idx title text pub_date date_tag item msg
    local title_cap text_cap msg_cap core_title
    is_true "${BAIDU_SEARCH_ENABLED:-false}" || return 1
    api_key=${BAIDU_SEARCH_API_KEY:-}
    [ -n "$api_key" ] || { ax5_set_err "未配置百度千帆 API Key"; return 1; }
    url=${BAIDU_SEARCH_URL:-https://qianfan.baidubce.com/v2/ai_search/web_search}
    [ -n "$url" ] || url='https://qianfan.baidubce.com/v2/ai_search/web_search'
    case "$url" in https://?*|http://?*) ;; *) ax5_set_err "百度千帆 API 地址格式无效"; return 1;; esac
    top_k=$(search_max_results)
    tr=$(search_infer_time_range "$query")
    recency_frag=''
    case "$tr" in
        day|week) recency_frag=',"search_recency_filter":"week"';;
        month) recency_frag=',"search_recency_filter":"month"';;
        year) recency_frag=',"search_recency_filter":"year"';;
    esac
    q_json=$(quote "$query") || return 1
    body=$(printf '{"messages":[{"role":"user","content":%s}],"search_source":"baidu_search_v2","edition":"lite","resource_type_filter":[{"type":"web","top_k":%s}]%s}' \
        "$q_json" "$top_k" "$recency_frag")
    work=$(mktemp -d /tmp/lx06-baidu.XXXXXX) || return 1
    ax5_write_auth_cfg "$work/hdr" "$api_key"
    printf '%s' "$body" >"$work/req"
    max_sec=$(ms_to_max_sec "${AX5_SEARCH_TIMEOUT_MS:-8000}")
    conn_sec=$(ms_to_conn_sec "$max_sec")
    curl_rc=0
    http_meta=$(curl -4 -q -sS --connect-timeout "$conn_sec" --max-time "$max_sec" --max-filesize 1048576 \
        -K "$work/hdr" -X POST --data-binary "@$work/req" \
        -o "$work/json" -w '%{http_code} %{time_namelookup}/%{time_connect}/%{time_appconnect}' "$url" 2>"$work/err") || curl_rc=$?
    http_code=${http_meta%% *}
    http_timing=${http_meta#* }
    [ "$http_timing" != "$http_meta" ] || http_timing=''
    if [ "$curl_rc" -ne 0 ] || [ "$http_code" != 200 ]; then
        err_msg=$(jsonfilter -i "$work/json" -e '@.message' 2>/dev/null || :)
        [ -n "$err_msg" ] || err_msg=$(jsonfilter -i "$work/json" -e '@.error.message' 2>/dev/null || :)
        [ -n "$err_msg" ] || err_msg=$(cat "$work/err" 2>/dev/null || :)
        err_msg=$(ax5_clean_text "$err_msg" | "$TOOL" clip 120)
        ax5_set_err "rc=${curl_rc} http=${http_code:-000}${http_timing:+ t=${http_timing}}${err_msg:+ ${err_msg}}"
        ax5_log "百度千帆搜索请求失败（rc=${curl_rc} http=${http_code:-000}${http_timing:+ t=${http_timing}}${err_msg:+ ${err_msg}}），尝试回退下一来源"
        rm -rf "$work"
        return 1
    fi
    # Decouple speech budget (direct headline readout) from LLM evidence budget.
    if [ "$mode" = headline ]; then
        title_cap=60
        text_cap=140
        msg_cap=500
    else
        title_cap=90
        text_cap=480
        msg_cap=1600
    fi
    msg=''
    idx=0
    while [ "$idx" -lt "$top_k" ]; do
        title=$(jsonfilter -i "$work/json" -e "@.references[$idx].title" 2>/dev/null || :)
        text=$(jsonfilter -i "$work/json" -e "@.references[$idx].content" 2>/dev/null || :)
        if [ -z "$text" ]; then
            text=$(jsonfilter -i "$work/json" -e "@.references[$idx].snippet" 2>/dev/null || :)
        fi
        pub_date=$(jsonfilter -i "$work/json" -e "@.references[$idx].date" 2>/dev/null || :)
        title=$(ax5_clean_text "$title")
        text=$(ax5_clean_text "$text")
        pub_date=$(printf '%s' "$pub_date" | sed -nE 's/^([0-9]{4}-[0-9]{2}-[0-9]{2}).*/\1/p')
        if [ -n "$pub_date" ]; then
            date_tag="[${pub_date}] "
        else
            date_tag=''
        fi
        # Strip duplicate title prefix from content (UTF-8 safe in C/BusyBox locale).
        if [ -n "$title" ] && [ -n "$text" ]; then
            case "$text" in
                "$title"*) text=${text#"$title"};;
                *)
                    core_title=$title
                    case "$core_title" in
                        *！?*) core_title=${core_title#*！};;
                        *!?*)  core_title=${core_title#*!};;
                        *：?*) core_title=${core_title#*：};;
                        *:?*)  core_title=${core_title#*:};;
                    esac
                    while :; do
                        case "$core_title" in
                            *！) core_title=${core_title%！};;
                            *!)  core_title=${core_title%!};;
                            *？) core_title=${core_title%？};;
                            *\?) core_title=${core_title%\?};;
                            *。) core_title=${core_title%。};;
                            *.)  core_title=${core_title%.};;
                            *' ') core_title=${core_title% };;
                            *) break;;
                        esac
                    done
                    if [ "${#core_title}" -ge 12 ]; then
                        case "$text" in
                            "$core_title"*) text=${text#"$core_title"};;
                        esac
                    fi;;
            esac
            while :; do
                case "$text" in
                    ' '*|'	'*) text=${text#?};;
                    ：*) text=${text#：};;
                    :*)  text=${text#:};;
                    ！*) text=${text#！};;
                    !*)  text=${text#!};;
                    ？*) text=${text#？};;
                    \?*) text=${text#\?};;
                    ，*) text=${text#，};;
                    ,*)  text=${text#,};;
                    。*) text=${text#。};;
                    .*)  text=${text#.};;
                    ；*) text=${text#；};;
                    \;*) text=${text#\;};;
                    -*)  text=${text#-};;
                    *) break;;
                esac
            done
        fi
        if [ -n "$title" ] || [ -n "$text" ]; then
            [ -z "$title" ] || title=$(printf '%s' "$title" | "$TOOL" clip "$title_cap")
            [ -z "$text" ] || text=$(printf '%s' "$text" | "$TOOL" clip "$text_cap")
            if [ -n "$title" ] && [ -n "$text" ]; then
                item="$((idx + 1)). ${date_tag}${title}：${text}"
            elif [ -n "$title" ]; then
                item="$((idx + 1)). ${date_tag}${title}"
            else
                item="$((idx + 1)). ${date_tag}${text}"
            fi
            if [ -n "$msg" ]; then msg="${msg}；${item}"; else msg=$item; fi
        fi
        idx=$((idx + 1))
    done
    rm -rf "$work"
    [ -n "$msg" ] || { ax5_set_err "返回为空或无有效结果"; ax5_log "百度千帆搜索无有效结果，尝试回退下一来源"; return 1; }
    msg=$(printf '%s' "$msg" | "$TOOL" clip "$msg_cap")
    ax5_log "搜索命中：百度千帆（${mode}）"
    printf '{"code":0,"message":%s}\n' "$(quote "$msg")"
}

search_via_builtin() {
    local query=$1 mode=${2:-news} raw=${3:-'{}'} helper out code message
    is_true "${SEARCH_BUILTIN_ENABLED:-true}" || return 1
    helper=$(helper_path mcp-web-tool __MCP_WEB_TOOL_SHA256__ emit_web_gz) || return 1
    case "$mode" in
        lookup)
            out=$(printf '{"query":%s}' "$(quote "$query")" | query_helper "$helper" --lookup) || return 1;;
        dated_news)
            out=$(printf '%s' "$raw" | query_helper env DB_WEATHER_CITY="${WEATHER_CITY:-北京}" "$helper" --dated news "$query") || return 1;;
        headline)
            out=$(printf '{"query":%s}' "$(quote '热点新闻')" | query_helper "$helper" --news) || return 1
            message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null || :)
            case "$message" in
                *热点简报*|*新闻简报*) ;;
                *) return 1;;
            esac;;
        *)
            out=$(printf '{"query":%s}' "$(quote "$query")" | query_helper "$helper" --news) || return 1;;
    esac
    [ -n "$out" ] || return 1
    code=$(printf '%s' "$out" | "$TOOL" get code 2>/dev/null || :)
    [ "$code" = 0 ] || return 1
    ax5_log "搜索命中：内置（${mode}）"
    printf '%s\n' "$out"
}

run_search_pipeline() {
    local query=$1 mode=${2:-news} raw=${3:-'{}'} order item any_enabled=0 out
    order=${SEARCH_PRIORITY:-builtin,baidu}
    ax5_log "收到搜索请求（${mode}，优先级=${order}）：${query}"
    while [ -n "$order" ]; do
        item=${order%%,*}
        if [ "$order" = "$item" ]; then order=; else order=${order#*,}; fi
        case "$item" in
            baidu)
                if is_true "${BAIDU_SEARCH_ENABLED:-false}"; then
                    any_enabled=1
                    if out=$(search_via_baidu "$query" "$mode") && [ -n "$out" ]; then
                        printf '%s\n' "$out"
                        return 0
                    fi
                fi;;
            builtin)
                if is_true "${SEARCH_BUILTIN_ENABLED:-true}"; then
                    any_enabled=1
                    if out=$(search_via_builtin "$query" "$mode" "$raw") && [ -n "$out" ]; then
                        printf '%s\n' "$out"
                        return 0
                    fi
                fi;;
        esac
    done
    if [ "$any_enabled" = 0 ]; then
        printf '%s\n' '{"code":1,"message":"搜索来源均已关闭，请在扩展配置中开启至少一个搜索来源。"}'
        return 0
    fi
    return 1
}

show_readiness() {
    local w_parts='' s_parts='' qw_st bd_st msg
    if is_true "${WEATHER_BUILTIN_ENABLED:-true}"; then w_parts='内置'; fi
    if is_true "${QWEATHER_ENABLED:-false}"; then
        if [ -n "${QWEATHER_URL:-}" ]; then qw_st='和风(已配地址)'; else qw_st='和风(未配地址)'; fi
        if [ -n "$w_parts" ]; then w_parts="${w_parts}/${qw_st}"; else w_parts=$qw_st; fi
    fi
    [ -n "$w_parts" ] || w_parts='已全部关闭'

    if is_true "${SEARCH_BUILTIN_ENABLED:-true}"; then s_parts='内置'; fi
    if is_true "${BAIDU_SEARCH_ENABLED:-false}"; then
        if [ -n "${BAIDU_SEARCH_API_KEY:-}" ]; then bd_st='百度(已配Key)'; else bd_st='百度(未配Key)'; fi
        if [ -n "$s_parts" ]; then s_parts="${s_parts}/${bd_st}"; else s_parts=$bd_st; fi
    fi
    [ -n "$s_parts" ] || s_parts='已全部关闭'

    msg="已读取网络搜索配置。天气：${w_parts} · 搜索：${s_parts}"
    printf '{"message":%s}\n' "$(quote "$msg")"
}
