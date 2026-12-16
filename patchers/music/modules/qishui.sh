# ============================================================================
# 汽水音乐免登录兜底（独立模块：patchers/music/modules/qishui.sh）
#   仅在「单选汽水」或「B站/抖音未命中(失败码 1/5/6/7/8)」时触发：
#   token(纯IPv4 open.douyin.com 优先, open.qishui.com 备选) → search → GetPlayInfo
#   → 原生 bilibili-pcm 独立音轨（完整支持柔和压低/续播/切歌/循环/停止），
#   仅当设备无 bilibili-pcm 二进制时退回 mediaplayer player_play_url 兜底。
#   响应全程进内存，不落盘（绕过 keeper RLIMIT_FSIZE=256KB 限制）。
# ============================================================================
qs_base=/data/lx06/qishui
qs_ct_file=$qs_base/client_token
qs_did_file=$qs_base/device_id
qs_queue=$state_dir/qishui-queue
qs_pcm_pool=$state_dir/qishui-pcm-pool
qs_index=$state_dir/qishui-index
qs_active=$state_dir/qishui-active
qs_token=
qs_body=
qs_http=''
qs_rc=0
qs_err=
qs_audio=
qs_title=
qs_artist=
QS_PREFIX=/api/luna/v1/platform
QS_UA='LunaOpenSDK/1.0.10'
QS_CTX=

qishui_enabled() {
    music_src_enabled src_qishui
}

qs_mlog() {
    music_log "[汽水] $1"
    printf '[汽水] %s\n' "$1" >&2
}

qs_nonce() {
    local n
    n=$(awk -v t="$(date +%s)$$" 'BEGIN{srand(t);printf "%d", int(rand()*90000)+10000}' 2>/dev/null) || n=
    case "$n" in ''|*[!0-9]*) n=12345;; esac
    printf '%s' "$n"
}

qs_params() {
    local did ts nonce r4
    mkdir -p "$qs_base" 2>/dev/null || :
    [ -d "$qs_base" ] || return 1
    if [ -s "$qs_did_file" ] && [ ! -L "$qs_did_file" ]; then
        did=$(tr -dc '0-9' <"$qs_did_file" 2>/dev/null) || did=
    fi
    case "$did" in ''|*[!0-9]*) did=;; esac
    if [ -z "$did" ] || [ "${#did}" -ne 19 ]; then
        r4=$(awk -v t="$(date +%s)$$" 'BEGIN{srand(t);printf "%07d", int(rand()*9000000)+1000000}' 2>/dev/null) || r4=1234567
        did=$(printf '19%s%s' "$(date +%s)" "$r4" | tr -dc '0-9' | cut -c1-19) || did=
        [ "${#did}" -eq 19 ] || did=1926812345678901234
        printf '%s' "$did" >"$qs_did_file" 2>/dev/null || :
    fi
    ts=$(date +%s)
    nonce=$(qs_nonce)
    QS_CTX="aid=765213&app_id=765213&app_name=byte_autoservice_lite&version_code=100010&version_name=1.0.10&channel=bydSong&sdk_aid=753999&caller_name=luna_open_sdk&sdk_version_code=100000100&sdk_version_name=0.0.1&sdk_channel=Test&vehicle_type=BYD&device_brand=BYD&device_type=BYD&device_platform=android&resolution=1920x1080&os_version=13&ac=wifi&device_id=$did&did=$did&iid=$did&vehicle_id=qishui-$did&_timestamp=$ts&_nonce=$nonce"
}

# 强制 IPv4 + HTTP/1.1 + 禁用环境代理，响应体进内存；错误详情落微型临时文件便于诊断
qs_request() {
    local url="$1" data="${2-}" raw= errf="$state_dir/qishui-err.$$" cert=
    qs_body=
    qs_http=''
    qs_rc=0
    qs_err=
    if [ -z "${SSL_CERT_FILE:-}" ] && [ -r /etc/ssl/certs/ca-certificates.crt ]; then
        cert=/etc/ssl/certs/ca-certificates.crt
    fi
    if [ -n "$data" ]; then
        if [ -n "$cert" ]; then
            if raw=$(printf '%s' "$data" | curl -4 -q -sS --http1.1 --noproxy '*' --proto '=https' \
                --cacert "$cert" --connect-timeout 8 --max-time 20 \
                -A "$QS_UA" -H "access-token: $qs_token" -H 'content-type: application/json' \
                --data-binary @- -w 'QSHTTP:%{http_code}' "$url" 2>"$errf"); then
                qs_rc=0
            else
                qs_rc=$?
            fi
        else
            if raw=$(printf '%s' "$data" | curl -4 -q -sS --http1.1 --noproxy '*' --proto '=https' \
                --connect-timeout 8 --max-time 20 \
                -A "$QS_UA" -H "access-token: $qs_token" -H 'content-type: application/json' \
                --data-binary @- -w 'QSHTTP:%{http_code}' "$url" 2>"$errf"); then
                qs_rc=0
            else
                qs_rc=$?
            fi
        fi
    else
        if [ -n "$cert" ]; then
            if raw=$(curl -4 -q -sS --http1.1 --noproxy '*' --proto '=https' \
                --cacert "$cert" --connect-timeout 8 --max-time 20 \
                -A "$QS_UA" -w 'QSHTTP:%{http_code}' "$url" 2>"$errf"); then
                qs_rc=0
            else
                qs_rc=$?
            fi
        else
            if raw=$(curl -4 -q -sS --http1.1 --noproxy '*' --proto '=https' \
                --connect-timeout 8 --max-time 20 \
                -A "$QS_UA" -w 'QSHTTP:%{http_code}' "$url" 2>"$errf"); then
                qs_rc=0
            else
                qs_rc=$?
            fi
        fi
    fi
    if [ "$qs_rc" != 0 ] && [ -s "$errf" ]; then
        qs_err=$(tr '\r\n' '  ' <"$errf" 2>/dev/null | cut -c1-120) || qs_err=
    fi
    rm -f "$errf" 2>/dev/null || :
    case "$raw" in
        *QSHTTP:*) qs_http=${raw##*QSHTTP:}; qs_body=${raw%QSHTTP:*} ;;
        *) qs_body=$raw ;;
    esac
}

qs_ensure_token() {
    local force="${1:-0}" tk= host=
    if [ "$force" = 1 ]; then
        qs_token=
        rm -f "$qs_ct_file" 2>/dev/null || :
    elif [ -z "$qs_token" ] && [ -s "$qs_ct_file" ] && [ ! -L "$qs_ct_file" ]; then
        tk=$(tr -dc 'A-Za-z0-9._-' <"$qs_ct_file" 2>/dev/null) || tk=
        [ -n "$tk" ] && qs_token=$tk
    fi
    [ -n "$qs_token" ] && return 0
    # 优先走纯 IPv4 的 open.douyin.com，失败再切 open.qishui.com
    for host in open.douyin.com open.qishui.com; do
        qs_request "https://${host}${QS_PREFIX}/client/token/get/?${QS_CTX}&trigger_type=cold_start"
        if [ "$qs_rc" = 0 ]; then
            tk=$(get "$qs_body" '@.client_token') || tk=
            if [ -n "$tk" ]; then
                qs_token=$tk
                printf '%s' "$tk" >"$qs_ct_file" 2>/dev/null || :
                return 0
            fi
            qs_mlog "令牌响应异常 host=$host http=$qs_http"
        else
            qs_mlog "令牌请求失败 host=$host rc=$qs_rc${qs_err:+ ($qs_err)}"
        fi
    done
    return 1
}

qs_search() {
    local q sid body= attempt=1
    q=$(printf '%s' "$1" | sed 's/\\/\\\\/g;s/"/\\"/g' | tr '\r\n' '  ')
    sid=$(cat /proc/sys/kernel/random/uuid 2>/dev/null) || sid=
    [ -n "$sid" ] || sid=11111111-2222-3333-4444-555555555555
    body="{\"q\":\"$q\",\"cursor\":\"0\",\"search_id\":\"$sid\",\"from_search_id\":\"$sid\",\"search_method\":\"input\",\"search_type\":\"track\",\"search_scene\":\"normal\",\"scene_name\":\"search\",\"ab_param\":\"\",\"last_viewed_media\":{},\"common_params\":{}}"
    while [ "$attempt" -le 2 ]; do
        qs_request "https://open.douyin.com${QS_PREFIX}/search/?${QS_CTX}" "$body"
        if [ "$qs_rc" != 0 ]; then
            qs_mlog "搜索失败 rc=$qs_rc${qs_err:+ ($qs_err)}"
            return 1
        fi
        case "$qs_body" in
            *'"result_groups"'*) return 0;;
        esac
        if [ "$attempt" = 1 ]; then
            qs_mlog "搜索异常 http=$qs_http，尝试刷新令牌重试"
            qs_ensure_token 1 || return 1
            attempt=2
            continue
        fi
        qs_mlog "搜索无结果 http=$qs_http"
        return 1
    done
    return 1
}

qs_cdn_url() {
    case "${1:-}" in
        https://?*)
            case "$1" in
                *'"'*|*\\*|*' '*|*"$tab"*|*"$newline"*) return 1;;
            esac
            return 0;;
        *) return 1;;
    esac
}

qs_lookup_pcm_info() {
    local tid="$1" upi_file="$state_dir/qs-upi-$1" upi= dur_raw= dur_ms= main_u= bak_u=
    case "$tid" in ''|*[!0-9]*) return 1;; esac
    [ -s "$upi_file" ] && [ ! -L "$upi_file" ] || return 1
    read -r upi <"$upi_file" 2>/dev/null || return 1
    case "$upi" in https://?*) ;; *) return 1;; esac
    qs_request "$upi"
    [ "$qs_rc" = 0 ] || { qs_mlog "取链失败 id=$tid rc=$qs_rc${qs_err:+ ($qs_err)}"; return 1; }
    main_u=$(get "$qs_body" '@.Result.Data.PlayInfoList[0].MainPlayUrl') || main_u=
    bak_u=$(get "$qs_body" '@.Result.Data.PlayInfoList[0].BackupPlayUrl') || bak_u=
    dur_raw=$(get "$qs_body" '@.Result.Data.Duration') || dur_raw=
    dur_ms=$(awk -v d="$dur_raw" 'BEGIN{ if (d+0 > 0) printf "%d", (d+0)*1000+0.5 }' 2>/dev/null) || dur_ms=
    case "$dur_ms" in ''|*[!0-9]*) dur_ms=0;; esac
    if ! qs_cdn_url "$main_u"; then
        if qs_cdn_url "$bak_u"; then
            main_u=$bak_u; bak_u=
        else
            qs_mlog "没有可用 HTTPS 直链 id=$tid http=$qs_http"
            return 1
        fi
    fi
    printf '%s\n%s\n' "$dur_ms" "$main_u"
    if qs_cdn_url "$bak_u" && [ "$bak_u" != "$main_u" ]; then
        printf '%s\n' "$bak_u"
    fi
    return 0
}

# 一屏最多 20 条里筛选并按匹配度排序（前 10 首）：
# - artist 模式：强匹配歌手名 + 优先整曲，压低无关翻唱 Cover（避免搜「伍佰」优先播 Cover）
# - song/search 模式：优先歌名精确匹配 + 歌手匹配 + 整曲
# 同时生成标准 7 列歌单行（供原生 bilibili-pcm 独立音轨播放）并保留旧队列文件做兜底
qs_queue_build() {
    local tmp_s= tmp_r= rows=0 tid= t= a= uf= up= u= dur= pen=0 r=0 sc=20 want= is_cover=0
    tmp_s=$state_dir/qishui-s.$$
    tmp_r=$state_dir/qishui-r.$$
    : >"$tmp_s" 2>/dev/null || :
    : >"$tmp_r" 2>/dev/null || :
    # 超过 40 个旧链接缓存时仅清理最老的一批，避免误删当前在播曲目
    ls -t "$state_dir"/qs-upi-* 2>/dev/null | sed '1,40d' | xargs rm -f 2>/dev/null || :
    want=${music_title:-${selection:-${artist:-}}}
    printf '%s' "$qs_body" | jsonfilter -e '@.data.result_groups[0].data[*].entity.track' 2>/dev/null |
    while IFS= read -r row; do
        [ -n "$row" ] || continue
        tid=$(get "$row" '@.base_info.id') || tid=
        case "$tid" in ''|*[!0-9]*) continue;; esac
        t=$(get "$row" '@.base_info.name') || t=
        [ -n "$t" ] || continue
        a=$(get "$row" '@.related_info.artist_links[0].name') || a=
        [ -n "$a" ] || a='-'
        uf=$(get "$row" '@.player_info.full.video_model_info.url_player_info') || uf=
        up=$(get "$row" '@.player_info.preview.video_model_info.url_player_info') || up=
        if [ -n "$uf" ]; then
            u=$uf
            dur=$(get "$row" '@.player_info.full.duration.duration_ms') || dur=
            [ -n "$dur" ] || dur=$(get "$row" '@.base_info.duration_ms') || dur=
            pen=0
        elif [ -n "$up" ]; then
            u=$up
            dur=$(get "$row" '@.player_info.preview.duration.duration_ms') || dur=
            [ -n "$dur" ] || dur=60000
            case "${scope:-}" in
                song|search) pen=4;;
                *) pen=8;;
            esac
        else
            continue
        fi
        case "$dur" in ''|*[!0-9]*) dur=180000;; esac
        if [ "$dur" -le 0 ] || [ "$dur" -gt 1080000 ]; then continue; fi
        is_cover=0
        case "$t" in
            *Cover*|*cover*|*COVER*|*翻唱*) is_cover=1;;
        esac
        sc=20
        if [ "${scope:-}" = artist ] || { [ -z "${music_title:-}" ] && [ -n "${artist:-}" ]; }; then
            if [ -n "${artist:-}" ]; then
                case "$a" in
                    *"$artist"*) sc=$((sc - 6));;
                    *) [ "$is_cover" = 1 ] && sc=$((sc + 4));;
                esac
            fi
            sc=$((sc + pen))
        else
            case "$t" in
                "$want") r=0;;
                *"$want"*) r=2;;
                *) r=5;;
            esac
            sc=$((20 + r + pen))
            if [ -n "${artist:-}" ]; then
                case "$a" in
                    *"$artist"*) sc=$((sc - 3));;
                    *) [ "$is_cover" = 1 ] && sc=$((sc + 2));;
                esac
            elif [ "$is_cover" = 1 ]; then
                sc=$((sc + 2))
            fi
        fi
        rows=$((rows + 1))
        t=$(printf '%s' "$t" | tr -d '\t\r\n')
        a=$(printf '%s' "$a" | tr -d '\t\r\n')
        printf '%s\n' "$u" >"$state_dir/qs-upi-$tid" 2>/dev/null || continue
        printf '%03d\t%03d\t%s\t%s\t%s\n' "$sc" "$rows" "$t" "$a" "$u" >>"$tmp_s" 2>/dev/null || :
        printf '%03d\t%03d\tqishui:%s\t%s\t汽水音乐\t%s\t%s\tfull\t\n' "$sc" "$rows" "$tid" "$dur" "$t" "$a" >>"$tmp_r" 2>/dev/null || :
        [ "$rows" -lt 20 ] || break
    done
    if [ ! -s "$tmp_r" ]; then
        rm -f "$tmp_s" "$tmp_r" 2>/dev/null || :
        return 1
    fi
    rm -f "$qs_queue" 2>/dev/null || :
    sort -n -k1,1 -k2,2 "$tmp_s" 2>/dev/null | head -n 10 | cut -f3- >"$qs_queue" || :
    qs_pcm_rows=$(sort -n -k1,1 -k2,2 "$tmp_r" 2>/dev/null | head -n 10 | cut -f3-) || qs_pcm_rows=
    rm -f "$tmp_s" "$tmp_r" 2>/dev/null || :
    [ -n "$qs_pcm_rows" ] || [ -s "$qs_queue" ] || return 1
    return 0
}

qs_resolve() {
    local upi="$1" au=
    case "$upi" in *'://'*) ;; *) return 1;; esac
    qs_request "$upi"
    [ "$qs_rc" = 0 ] || { qs_mlog "取链失败 rc=$qs_rc${qs_err:+ ($qs_err)}"; return 1; }
    au=$(get "$qs_body" '@.Result.Data.PlayInfoList[0].MainPlayUrl') || au=
    [ -n "$au" ] || au=$(get "$qs_body" '@.Result.Data.PlayInfoList[0].BackupPlayUrl') || au=
    case "$au" in
        https://?*|http://?*) qs_audio=$au; return 0;;
    esac
    qs_mlog "没有明文直链 http=$qs_http"
    return 1
}

qishui_emit_json() {
    local ed="$1" msg="$2" esc=
    if [ -r /usr/share/libubox/jshn.sh ]; then
        (
            . /usr/share/libubox/jshn.sh
            json_init
            json_add_int code 0
            json_add_int end_dialog "$ed"
            json_add_string message "$msg"
            json_dump
        ) && return 0
    fi
    esc=$(printf '%s' "$msg" | sed 's/\\/\\\\/g;s/"/\\"/g' | tr '\r\n' '  ')
    printf '{"code":0,"end_dialog":%s,"message":"%s"}\n' "$ed" "$esc"
}

# 旧版兜底（仅当设备无 bilibili-pcm 二进制时使用）
qs_submit() {
    local st= status= req= esc= i=0
    public_teardown_music || :
    st=$(ubus -S -t 2 call mediaplayer player_get_play_status 2>/dev/null) || st=
    if [ "$(get "$st" '@.code')" = 0 ]; then
        status=$(get "$st" '@.info.status') || status=
        case "$status" in
            1|2) stop_player >/dev/null 2>&1 || :; sleep 0.2;;
        esac
    fi
    esc=$(printf '%s' "$qs_audio" | sed 's/\\/\\\\/g;s/"/\\"/g') || esc=
    req=$(printf '{"url":"%s","type":3,"media":"common","src":"lx06"}' "$esc") || req=
    [ -n "$req" ] || return 1
    ubus -t 4 call mediaplayer player_play_url "$req" >/dev/null 2>&1 || :
    while [ "$i" -lt 5 ]; do
        sleep 0.5
        i=$((i + 1))
        st=$(ubus -S -t 2 call mediaplayer player_get_play_status 2>/dev/null) || continue
        [ "$(get "$st" '@.code')" = 0 ] || continue
        if [ "$(get "$st" '@.info.status')" = 1 ]; then
            if [ "${LX06_MCP_SESSION:-0}" = 1 ]; then
                /bin/wakeup.sh --lx06-music-start >/dev/null 2>&1 || :
            fi
            return 0
        fi
    done
    if [ "${LX06_MCP_SESSION:-0}" = 1 ]; then
        /bin/wakeup.sh --lx06-music-start >/dev/null 2>&1 || :
    fi
    qs_mlog "起播未确认（已提交，可能仍在缓冲）"
    return 0
}

qishui_play_index() {
    local n="$1" line= upi=
    [ -s "$qs_queue" ] || return 1
    line=$(awk -v n="$n" 'NR == n + 1' "$qs_queue" 2>/dev/null) || line=
    [ -n "$line" ] || return 1
    qs_title=$(printf '%s' "$line" | cut -f1) || qs_title=
    qs_artist=$(printf '%s' "$line" | cut -f2) || qs_artist=
    upi=$(printf '%s' "$line" | cut -f3) || upi=
    [ -n "$upi" ] || return 1
    qs_resolve "$upi" || return 1
    qs_submit || return 1
    printf '%s\n' "$n" >"$qs_index" 2>/dev/null || :
    : >"$qs_active" 2>/dev/null || :
    return 0
}

# 兜底入口：$1 = 失败码；返回 0 表示已用汽水播上并输出 MCP 响应
qishui_fallback() {
    local why="${1:-}" q= qs_pcm_rows= qs_fail=0 old_req_pid=
    local page_extra= from_cache=0 deferred_guard=1 deferred_receipt= deferred_released=0
    case "$why" in
        1|5|6|7|8) ;;
        *) return 1;;
    esac
    qishui_enabled || { qs_mlog '面板已关闭汽水音乐，跳过'; return 1; }
    command -v curl >/dev/null 2>&1 || { qs_mlog '设备缺少 curl，无法联网'; return 1; }
    command -v jsonfilter >/dev/null 2>&1 || { qs_mlog '设备缺少 jsonfilter'; return 1; }
    case "${scope:-}" in
        song|search)
            if [ -n "${artist:-}" ] && [ -n "${music_title:-}" ]; then
                q="$artist $music_title"
            elif [ -n "${music_title:-}" ]; then
                q=$music_title
            else
                q=${selection:-}
            fi;;
        artist) q=${artist:-${selection:-}};;
        album) q=${music_album:-${selection:-}};;
        random|chart) q='抖音热歌';;
        theme) q=${selection:-热门歌曲};;
        *) q=${selection:-${artist:-}};;
    esac
    q=$(printf '%s' "$q" | sed 's/的歌//g;s/专辑//g;s/的/ /g;s/^ *//;s/ *$//') || q=
    [ -n "$q" ] || { qs_mlog "原因=$why 但没解析出歌名/歌手（scope=${scope:-}）"; return 1; }
    qs_mlog "兜底启动 原因=$why 查询=[$q]"
    if [ -z "${public_request:-}" ]; then
        public_clear_idle_scratch
        { read -r _ old_req_pid _ <"$state_dir/play-request"; } 2>/dev/null || old_req_pid=
        public_request_begin || { qs_mlog "无法创建播放请求"; return 1; }
        public_reclaim_old_tasks "$old_req_pid"
    fi
    flock -u 9
    qs_params || { public_lock_refill || :; qs_mlog "参数初始化失败"; return 1; }
    qs_ensure_token || { public_lock_refill || :; qs_mlog "令牌不可用"; return 1; }
    qs_mlog "搜索「$q」"
    qs_search "$q" || { public_lock_refill || :; return 1; }
    qs_queue_build || { public_lock_refill || :; qs_mlog "没有可播候选"; return 1; }
    qs_mlog "候选 $(printf '%s\n' "$qs_pcm_rows" | wc -l) 首，准备走独立 PCM 音轨起播"
    public_lock_refill && public_request_current "$public_request" || { qs_mlog "请求已被新任务接管"; return 1; }
    if [ -n "$qs_pcm_rows" ] && public_pcm_binary >/dev/null 2>&1; then
        rm -f "$qs_active" 2>/dev/null || :
        printf '%s\n' "$qs_pcm_rows" >"$qs_pcm_pool.new" 2>/dev/null &&
            mv -f "$qs_pcm_pool.new" "$qs_pcm_pool" 2>/dev/null || :
        if public_prepare_play_context; then
            if begin_public_playlist "$qs_pcm_rows"; then
                return 0
            else
                qs_fail=$?
            fi
            if [ "$qs_fail" = 3 ] && [ "${LX06_MCP_SESSION:-0}" = 1 ] && public_defer_pcm_pick "$qs_pcm_rows"; then
                return 0
            fi
            qs_mlog "独立 PCM 音轨起播未通过 rc=$qs_fail"
            return 1
        fi
        qs_mlog "播放上下文未就绪"
        return 1
    fi
    if qishui_play_index 0; then
        music_log "已起播 入口=$music_entry 源=汽水音乐 歌手=${qs_artist:--} 歌名=$qs_title 歌单曲目=$(wc -l <"$qs_queue" 2>/dev/null || echo 1)"
        qishui_emit_json 1 "已从汽水音乐播放《${qs_title}》${qs_artist:+（$qs_artist）}。"
        return 0
    fi
    qs_mlog "提交播放失败"
    return 1
}

# rc158+ 按需续播：从汽水候选池挑选未播曲目交给官方 music_try_next（32槽环形队列）
qishui_pool_next() {
    local slot="$1" current_index="$2" rows= cur_url=
    [ -s "$qs_pcm_pool" ] && [ ! -L "$qs_pcm_pool" ] || return 1
    cur_url=${current%%"$tab"*}
    if [ -s "$state_dir/recent-music" ]; then
        rows=$(CUR_URL="$cur_url" awk -F '\t' '
            NR == FNR { rec[$1] = 1; next }
            NF >= 6 && $1 ~ /^qishui:[0-9]+$/ && $1 != ENVIRON["CUR_URL"] && !($1 in rec) { print }
        ' "$state_dir/recent-music" "$qs_pcm_pool" 2>/dev/null) || rows=
    fi
    if [ -z "$rows" ]; then
        rows=$(CUR_URL="$cur_url" awk -F '\t' '
            NF >= 6 && $1 ~ /^qishui:[0-9]+$/ && $1 != ENVIRON["CUR_URL"] { print }
        ' "$qs_pcm_pool" 2>/dev/null) || rows=
    fi
    [ -n "$rows" ] || return 1
    music_try_next "$slot" "$current_index" "$rows"
}

# 汽水激活期间的切歌；仅当 $qs_active 存在时接管，不影响 B站/抖音
qishui_skip() {
    local act="$1" cur=0 n=0 msg= ed=1
    [ -f "$qs_active" ] || return 1
    case "$act" in next|previous|replay) ;; *) return 1;; esac
    cur=$(cat "$qs_index" 2>/dev/null) || cur=0
    case "$cur" in ''|*[!0-9]*) cur=0;; esac
    case "$act" in
        next) n=$((cur + 1)); ed=$(music_end_dialog_flag end_dialog_next);;
        previous) n=$((cur - 1)); [ "$n" -ge 0 ] || n=0; ed=$(music_end_dialog_flag end_dialog_previous);;
        *) n=$cur; ed=1;;
    esac
    qs_params || return 1
    qs_ensure_token || return 1
    if ! qishui_play_index "$n"; then
        rm -f "$qs_active" 2>/dev/null || :
        error '没有更多汽水歌单曲目。'
    fi
    case "$act" in
        next) msg="已播放下一首《${qs_title}》。";;
        previous) msg="已播放上一首《${qs_title}》。";;
        *) msg="已重新播放《${qs_title}》。";;
    esac
    qs_mlog "[成功] $msg"
    qishui_emit_json "$ed" "$msg"
    return 0
}

qishui_stop_active() {
    local r= _ed=
    [ -f "$qs_active" ] || return 1
    r=$(stop_player) || r=
    [ "$(get "$r" '@.code')" = 0 ] || error '播放器没有响应。'
    rm -f "$qs_queue" "$qs_index" "$qs_active" 2>/dev/null || :
    public_teardown_music || :
    qs_mlog "汽水播放已停止"
    _ed=$(music_end_dialog_flag end_dialog_stop)
    qishui_emit_json "$_ed" '音乐已停止。'
    return 0
}
