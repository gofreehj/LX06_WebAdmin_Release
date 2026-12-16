#!/bin/sh
# LX06-LOG-NAME: 流式级联
# LX06-SCRIPT-VERSION: V20261216-rc156
# LX06-RUN: root
# LX06-RESIDENT: on
# LX06-INSTALL: root
# LX06-AUDIO-MODE: cloud-e2e
# LX06-LOCALWAKEUP: on
# LX06-LOCAL-ADMISSION: epoch-v1
# LX06-OFFICIALWAKEUP: on
# 小爱通道唤醒词=打开级联,召唤级联
# 日志直接输出到 stdout/stderr，固件自动收集并限制为 256 KiB，点击“日志”即可查看。
# WEBD-UNINSTALL-TIMEOUT: 30
# 用户设置：Web88 → 本脚本“扩展”。已保存的设置优先于脚本默认值，上传新版保留。
# LX06-RELEASE: V20261216-rc156
# LX06-SETTINGS: official_wake
# LX06-SESSION-MANAGED: on
# LX06-EXTENSION-BEGIN
# {"version":1,"title":"流式级联 · AX5 桥接","description":"连接局域网 AX5 xiaoai_cascade_server（ASR + LLM + TTS）。问候语留空由 AX5 播报，填写后本机缓存零延迟播报并支持重新生成。保存后下次对话生效。","load":"load","fields":[{"name":"CS_AX5_HOST","label":"AX5 局域网 IP","type":"text","maxBytes":64,"env":"CS_AX5_HOST","default":"192.168.31.1"},{"name":"CS_AX5_PORT","label":"AX5 端口","type":"number","min":1,"max":65535,"format":"integer","env":"CS_AX5_PORT","default":"5100"},{"name":"CS_AX5_TOKEN","label":"共享 Token（留空保留原值）","type":"password","maxBytes":64,"env":"CS_AX5_TOKEN"},{"name":"official_wake","label":"小爱通道词（留空关闭）","type":"text","format":"aliases","default":"打开级联,召唤级联"},{"name":"MODEL_GREETING","label":"唤醒后问候语（留空由 AX5 播报）","type":"text","maxBytes":240,"env":"MODEL_GREETING","default":"我在呢，请说。"},{"name":"CS_MCP_SCRIPTS","label":"MCP 扩展","type":"textarea","env":"CS_MCP_SCRIPTS","default":"[{\"id\":\"row_1\",\"fields\":{\"script\":\"time_mcp.sh\"}},{\"id\":\"row_2\",\"fields\":{\"script\":\"weather_mcp.sh\"}},{\"id\":\"row_3\",\"fields\":{\"script\":\"news_mcp.sh\"}},{\"id\":\"row_4\",\"fields\":{\"script\":\"mijia_mcp.sh\"}},{\"id\":\"row_5\",\"fields\":{\"script\":\"online_music_mcp.sh\"}},{\"id\":\"row_6\",\"fields\":{\"script\":\"kids_story_mcp.sh\"}}]","maxBytes":2048},{"name":"CS_MCP_CATALOG","label":"可用的 MCP 脚本","type":"select","default":"mijia_mcp.sh","options":["time_mcp.sh","weather_mcp.sh","news_mcp.sh","mijia_mcp.sh","online_music_mcp.sh","kids_story_mcp.sh"],"dynamic":true,"maxBytes":64},{"name":"CS_INPUT_GAIN_DB","label":"声音增益（0.0 dB 无增益）","type":"number","widget":"slider","min":-12,"max":12,"step":0.5,"precision":1,"center":0,"unit":"dB","env":"CS_INPUT_GAIN_DB","default":"0.0"},{"name":"CS_AX5_BUILTIN_TOOLS","label":"天气/搜索工具来源","type":"select","options":["auto","lx06","ax5","both"],"optionLabels":["优先 WebAdmin 本机 MCP（防重复，推荐）","仅用 WebAdmin 本机 MCP（关闭 AX5 内置）","优先 AX5 内置天气/搜索（隐藏本机天气/搜索）","同时启用两端工具（便于对比）"],"env":"CS_AX5_BUILTIN_TOOLS","default":"auto","group":"高级设置"},{"name":"CS_PLAYBACK","label":"播放回复","type":"select","options":["0","1"],"widget":"switch","env":"CS_PLAYBACK","default":"1","group":"高级设置"},{"name":"CS_PLAYBACK_TAIL_MUTE_MS","label":"尾音保护（毫秒，0 关闭）","type":"number","min":0,"max":5000,"format":"integer","env":"CS_PLAYBACK_TAIL_MUTE_MS","default":"300","group":"高级设置"},{"name":"CS_CONNECT_TIMEOUT_MS","label":"AX5 连接超时（毫秒）","type":"number","min":1000,"max":30000,"format":"integer","env":"CS_CONNECT_TIMEOUT_MS","default":"3000","group":"高级设置"},{"name":"CS_IDLE_SECONDS","label":"无交互退出时间（秒，0 禁用）","type":"number","min":0,"max":3600,"format":"integer","env":"CS_IDLE_SECONDS","default":"120","group":"高级设置"},{"name":"CS_MAX_SECONDS","label":"最长会话时间（秒）","type":"number","min":30,"max":86400,"format":"integer","env":"CS_MAX_SECONDS","default":"900","group":"高级设置"},{"name":"CS_ALSA_DEVICE","label":"ALSA 播放设备","type":"select","options":["notify","default"],"optionLabels":["notify（推荐，兼容音乐压低）","default"],"env":"CS_ALSA_DEVICE","default":"notify","group":"高级设置"}],"actions":[{"id":"load","label":"读取当前配置","fields":[]},{"id":"verify","label":"测试 AX5 连接并保存","fields":["CS_AX5_HOST","CS_AX5_PORT","CS_AX5_TOKEN","official_wake","MODEL_GREETING","CS_MCP_SCRIPTS","CS_INPUT_GAIN_DB","CS_AX5_BUILTIN_TOOLS","CS_PLAYBACK","CS_PLAYBACK_TAIL_MUTE_MS","CS_CONNECT_TIMEOUT_MS","CS_IDLE_SECONDS","CS_MAX_SECONDS","CS_ALSA_DEVICE"]},{"id":"save","label":"保存设置","fields":["CS_AX5_HOST","CS_AX5_PORT","CS_AX5_TOKEN","official_wake","MODEL_GREETING","CS_MCP_SCRIPTS","CS_INPUT_GAIN_DB","CS_AX5_BUILTIN_TOOLS","CS_PLAYBACK","CS_PLAYBACK_TAIL_MUTE_MS","CS_CONNECT_TIMEOUT_MS","CS_IDLE_SECONDS","CS_MAX_SECONDS","CS_ALSA_DEVICE"]}],"conditions":[{"id":"play-off","source":"settings.CS_PLAYBACK","equals":"0"},{"id":"play-on","source":"settings.CS_PLAYBACK","equals":"1"}],"visibility":[{"target":"fields.CS_MCP_CATALOG","conditions":["play-off","play-on"]}],"flow":{"initial":"connect","steps":[{"id":"connect","title":"连接 AX5","fields":["CS_AX5_HOST","CS_AX5_PORT","CS_AX5_TOKEN"],"actions":["verify","save"],"description":"输入局域网 AX5 地址与端口，测试通过后自动保存并进入完整配置。"},{"id":"configure","title":"对话与 MCP 设置","fields":["MODEL_GREETING","official_wake","CS_MCP_SCRIPTS","CS_MCP_CATALOG","CS_INPUT_GAIN_DB","CS_AX5_HOST","CS_AX5_PORT","CS_AX5_TOKEN","CS_AX5_BUILTIN_TOOLS","CS_PLAYBACK","CS_PLAYBACK_TAIL_MUTE_MS","CS_CONNECT_TIMEOUT_MS","CS_IDLE_SECONDS","CS_MAX_SECONDS","CS_ALSA_DEVICE"],"actions":["save","verify"],"description":"支持米家、音乐、故事、搜索等本机 MCP 扩展；高级设置可切换 AX5 内置与本机天气/搜索工具来源。"}]},"row_types":[{"id":"local_mcp","fields":[{"name":"script","label":"MCP 扩展模块","type":"text","required":true,"maxBytes":64,"options_source":"CS_MCP_CATALOG"}]}],"repeat_inputs":[{"id":"CS_MCP_SCRIPTS","row_type":"local_mcp","minRows":0,"maxRows":8,"display_field":"script"}]}
# LX06-EXTENSION-END

export CS_AX5_HOST='192.168.31.1'
export CS_AX5_PORT='5100'
export CS_AX5_TOKEN=''
export MODEL_GREETING='我在呢，请说。'
export CS_INPUT_GAIN_DB='0.0'
export CS_AX5_BUILTIN_TOOLS='auto'
export CS_PLAYBACK='1'
export CS_PLAYBACK_TAIL_MUTE_MS='300'
export CS_CONNECT_TIMEOUT_MS='3000'
export CS_IDLE_SECONDS='120'
export CS_MAX_SECONDS='900'
export CS_ALSA_DEVICE='notify'
if [ "${CS_MCP_SCRIPTS+x}" != x ]; then
  export CS_MCP_SCRIPTS='[{"id":"row_1","fields":{"script":"time_mcp.sh"}},{"id":"row_2","fields":{"script":"weather_mcp.sh"}},{"id":"row_3","fields":{"script":"news_mcp.sh"}},{"id":"row_4","fields":{"script":"mijia_mcp.sh"}},{"id":"row_5","fields":{"script":"online_music_mcp.sh"}},{"id":"row_6","fields":{"script":"kids_story_mcp.sh"}}]'
fi

BASE=/data/lx06/cascade
APPS_DIR=/data/lx06/apps
BIN=$BASE/cascade-bridge
XA=/usr/lib/lx06/xiaoai
SETTINGS=/usr/lib/lx06/script-settings
WWEV=/tmp/lx06-wake-cascade_watch.sh.event
CLIENT_SHA='__CLIENT_SHA256__'
SPID=
WARMUP_PID=

log() { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*"; }

# An extension action must never install clients, open audio, or start a chat.
cascade_mcp_catalog_json() {
  _cat_count=0
  printf '['
  for _p in "$APPS_DIR"/*.sh; do
    [ -f "$_p" ] && [ ! -L "$_p" ] || continue
    _n=${_p##*/}
    case "$_n" in *[!A-Za-z0-9._-]*) continue;; esac
    [ "${#_n}" -le 64 ] || continue
    _d=$(head -c 1024 "$_p" 2>/dev/null || :)
    printf '%s\n' "$_d" | grep -Eq '^# LX06-(HOME-MCP: 1|MUSIC-MCP: 1|MCP-TOOL: [a-z][a-z0-9_.]{0,45})$' || continue
    [ "$_cat_count" -eq 0 ] || printf ','
    printf '{"value":"%s","label":"%s"}' "$_n" "$_n"
    _cat_count=$((_cat_count + 1))
    [ "$_cat_count" -lt 48 ] || break
  done
  printf ']'
}

cascade_setup_step() {
  if [ -f "$BASE/.configured" ] || "$SETTINGS" run "$0" /bin/sh -c 'test -n "$CS_AX5_TOKEN"' >/dev/null 2>&1; then
    printf '%s' configure
  else
    printf '%s' connect
  fi
}

cascade_setup_event() {
  _cfg=$("$SETTINGS" show "$0") || { printf '%s\n' "$_cfg"; return 1; }
  _vals=$(printf '%s' "$_cfg" | /usr/bin/lx06-model-tool get values) || return 1
  _cat=$(cascade_mcp_catalog_json)
  printf '{"step":"%s","message":"%s","options":{"CS_MCP_CATALOG":%s},"values":%s}\n' "$1" "$2" "$_cat" "$_vals"
}

cascade_setup_save() {
  _mode=$1
  _step=$(cascade_setup_step)
  _req=$(cat) || return 2
  _fields=$(printf '%s' "$_req" | /usr/bin/lx06-model-tool get values) || return 2
  if [ "$_mode" = verify ]; then
    if [ ! -x "$BIN" ]; then
      cascade_setup_event "$_step" '客户端尚未解包，请先点击「保存设置」并在脚本维护中启动本脚本后再测试连接。'
      return 1
    fi
    LX06_CS_SETUP_HOST=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_AX5_HOST) || return 2
    LX06_CS_SETUP_PORT=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_AX5_PORT) || return 2
    LX06_CS_SETUP_TOKEN=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_AX5_TOKEN) || return 2
    if [ -z "$LX06_CS_SETUP_HOST" ]; then
      cascade_setup_event "$_step" '请输入 AX5 局域网 IP（配置未覆盖）。'
      return 1
    fi
    export LX06_CS_SETUP_HOST LX06_CS_SETUP_PORT LX06_CS_SETUP_TOKEN
    _probe_rc=0
    LD_LIBRARY_PATH=/usr/lib GLIBC_TUNABLES=glibc.pthread.rseq=0 "$SETTINGS" run "$0" /bin/sh -c '
      export CS_AX5_HOST="$LX06_CS_SETUP_HOST" CS_AX5_PORT="$LX06_CS_SETUP_PORT"
      [ -z "$LX06_CS_SETUP_TOKEN" ] || export CS_AX5_TOKEN="$LX06_CS_SETUP_TOKEN"
      unset LX06_CS_SETUP_HOST LX06_CS_SETUP_PORT LX06_CS_SETUP_TOKEN
      exec "$1" --check
    ' probe "$BIN" >/dev/null 2>&1 || _probe_rc=$?
    unset LX06_CS_SETUP_HOST LX06_CS_SETUP_PORT LX06_CS_SETUP_TOKEN
    case "$_probe_rc" in
      0) ;;
      2) cascade_setup_event "$_step" 'AX5 拒绝了连接握手（配置未覆盖），请核对 Token 与 allowed_client_ip。'; return 1;;
      3) cascade_setup_event "$_step" 'AX5 地址格式无效（配置未覆盖），请输入有效局域网 IPv4 地址。'; return 1;;
      *) cascade_setup_event "$_step" '无法连接到 AX5（配置未覆盖），请核对 IP、端口与服务端状态。'; return 1;;
    esac
  fi
  if ! _saved=$(printf '{"action":"save","values":%s}\n' "$_fields" | "$SETTINGS" save "$0"); then
    printf '%s\n' "$_saved"
    return 2
  fi
  [ ! -d "$BASE" ] || : > "$BASE/.configured" 2>/dev/null || :
  _gtip=
  _gwant=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get MODEL_GREETING 2>/dev/null || :)
  if [ -n "$_gwant" ]; then
    _gcache="/data/lx06/greetings/${0##*/}/greeting.cache"
    _ghave=
    [ ! -f "$_gcache" ] || _ghave=$(dd if="$_gcache" bs=241 count=1 2>/dev/null | tr -d '\0')
    [ "$_ghave" = "$_gwant" ] || _gtip='（问候语缓存待更新，可点「重新生成问候」立即生效）'
  fi
  if [ "$_mode" = verify ]; then
    cascade_setup_event configure "AX5 连接验证成功，配置已保存。${_gtip}"
  else
    cascade_setup_event configure "AX5 级联桥接设置已保存。${_gtip}"
  fi
  return 0
}

if [ "${1:-}" = --web-action ]; then
  case "${2:-}" in
    load) cascade_setup_event "$(cascade_setup_step)" ''; exit $?;;
    save|verify) cascade_setup_save "$2"; exit $?;;
    *) exit 2;;
  esac
fi

if [ "${1:-}" = --uninstall ]; then
  "$SETTINGS" forget "$0" || exit 2
  rm -rf "$BASE" "/data/lx06/greetings/${0##*/}" /tmp/lx06-cs-session.*
  rm -f "$WWEV" /tmp/lx06-cs-resident.lock
  exit 0
fi

[ "$(id -u)" = 0 ] || { log '请以 root 运行'; exit 2; }

extract_embedded_gzip() {
  LC_ALL=C awk -v name="$1" '
    $0=="# LX06-GZIP-BEGIN " name { payload=1; next }
    $0=="# LX06-GZIP-END " name && payload { print "@complete"; exit }
    payload && NF {
      if (split($0, row, "\047") != 3 || row[1] != "printf " ||
          row[3] != " >> \"$WORK/" name ".gz\"" ||
          row[2] !~ /^(\\[0-3][0-7][0-7])+$/) exit 1
      print row[2]
    }
  ' "$0" | (
    while IFS= read -r octal; do
      [ "$octal" != '@complete' ] || exit 0
      printf "$octal" || exit 1
    done
    exit 1
  )
}

ensure_install() (
  # Lift keeper's default 256KB file-size cap and ensure /data has >=512KB free.
  ulimit -f unlimited 2>/dev/null || ulimit -f 26214400 2>/dev/null || true
  mkdir -p "$BASE" || return 1
  exec 9>"$BASE/.install.lock"
  flock -x 9 || return 1
  [ -x "$BIN" ] && [ "$(sha256sum "$BIN" | awk '{print $1}')" = "$CLIENT_SHA" ] && return 0
  _free=$(df -k /data 2>/dev/null | awk 'NR==2{print $4}')
  case "$_free" in ''|*[!0-9]*) _free=999999;; esac
  [ "$_free" -ge 512 ] || return 1
  WORK=$BASE/.install
  [ ! -L "$WORK" ] || return 1
  (umask 077; mkdir -p "$WORK") || return 1
  install_cleanup() { rm -f "$WORK/client.gz" "$WORK/client"; rmdir "$WORK" 2>/dev/null; :; }
  trap install_cleanup EXIT
  trap 'exit 1' TERM INT
  rm -f "$WORK/client.gz" "$WORK/client" || return 1
  extract_embedded_gzip client >"$WORK/client.gz" || return 1
  if gzip -dc "$WORK/client.gz" > "$WORK/client" &&
     [ "$(sha256sum "$WORK/client" | awk '{print $1}')" = "$CLIENT_SHA" ]; then
    chmod 700 "$WORK/client" && mv -f "$WORK/client" "$BIN"
    result=$?
  else
    result=1
  fi
  return "$result"
)

cascade_warmup_greeting() {
  # Pre-warm native greeting.cache when idle if missing or text mismatches,
  # so the very first wake plays the cached local greeting immediately.
  [ -x "${SETTINGS:-}" ] && [ -f "$0" ] || return 0
  _gcache="/data/lx06/greetings/${0##*/}/greeting.cache"
  _gwant=$("$SETTINGS" run "$0" sh -c 'printf "%s" "${MODEL_GREETING:-}"' 2>/dev/null || :)
  [ -n "$_gwant" ] || return 0
  if [ -f "$_gcache" ]; then
    _ghave=$(dd if="$_gcache" bs=241 count=1 2>/dev/null | tr -d '\0')
    [ "$_ghave" = "$_gwant" ] && return 0
  fi
  "$SETTINGS" greeting-upload "$0" >/dev/null 2>&1 &
  WARMUP_PID=$!
  return 0
}

speak_cascade_notice() {
  ubus -t 3 call mibrain text_to_speech "$(printf '{"text":"%s","play":1,"save":0}' "$1")" >/dev/null 2>&1 || :
}

worker() {
  ensure_install || { log '[错误] 流式级联客户端解压或校验失败，请检查 DATA 空间与脚本完整性'; return 24; }
  SESSION=/tmp/lx06-cs-session.$$
  (umask 077; mkdir "$SESSION") || return 2
  FIFO=$SESSION/mic
  LT=; LC=
  cleanup() {
    trap - EXIT
    [ -n "$LC" ] && kill -TERM "$LC" 2>/dev/null
    [ -n "$LT" ] && kill -TERM "$LT" 2>/dev/null
    rm -f "$FIFO" "$SESSION/ready"
    rmdir "$SESSION" 2>/dev/null
    :
  }
  trap cleanup EXIT
  trap 'exit 143' TERM INT
  mkfifo "$FIFO" || return 2
  export CS_MIC_FIFO="$FIFO" CS_APPS_DIR="$APPS_DIR" LX06_SCRIPT_ID="${0##*/}" LD_LIBRARY_PATH=/usr/lib
  GLIBC_TUNABLES=glibc.pthread.rseq=0 "$XA/processed-mic-read" --name "cs-$$" --ready-file "$SESSION/ready" > "$FIFO" 2>/dev/null &
  LT=$!
  GLIBC_TUNABLES=glibc.pthread.rseq=0 "$SETTINGS" run "$0" "$BIN" &
  LC=$!
  log "[信息] 已唤醒流式级联，开始对话（worker=$$ client=$LC）"
  while kill -0 "$LC" 2>/dev/null; do
    if ! kill -0 "$LT" 2>/dev/null; then
      sleep .2
      kill -0 "$LC" 2>/dev/null && { log '[警告] 麦克风通道中断，正在结束对话'; return 0; }
      break
    fi
    sleep .2
  done
  wait "$LC"; result=$?; LC=
  if [ "$result" = 0 ]; then
    log '[信息] 流式级联本次对话已结束'
    return 0
  fi
  log "[警告] 流式级联会话异常结束（退出码 $result）"
  return "$result"
}

local_session() {
  ticket=${2:-}
  epoch=; expires=
  case "$ticket" in
    *:*) epoch=${ticket%%:*}; expires=${ticket#*:};;
    '') ;;
    *) return 2;;
  esac
  [ -z "$ticket" ] || { [ -n "$epoch" ] && [ -n "$expires" ]; } || return 2
  if [ -n "${WARMUP_PID:-}" ]; then
    kill -TERM "$WARMUP_PID" 2>/dev/null || :
    wait "$WARMUP_PID" 2>/dev/null || :
    WARMUP_PID=
  fi
  "$SETTINGS" run "$0" sh -c '
    limit=${CS_MAX_SECONDS:-900}
    case "$limit" in ""|*[!0-9]*|0*|??????*) limit=900;; esac
    [ "$limit" -ge 30 ] || limit=30
    [ "$limit" -le 86400 ] || limit=86400
    export LX06_DIALOG_LIGHTS=1 LX06_SESSION_MAX_SECONDS="$limit"
    if [ -n "$4" ]; then
      exec "$1/session-run" run-local cascade_watch.sh "$4" "$5" sh "$2" --session-worker
    fi
    exec "$1/session-run" run cascade_watch.sh sh "$2" --session-worker
  ' lx06 "$XA" "$0" "${1:-}" "$epoch" "$expires" &
  SPID=$!
  wait "$SPID"; result=$?; SPID=
  case "$result" in
    0|75|124|130|143) ;;
    21) speak_cascade_notice '级联服务拒绝了连接，请到管理页面脚本配置中检查共享令牌与允许的音箱地址。';;
    22) speak_cascade_notice '级联服务端地址格式无效，请到管理页面脚本配置中填写正确的局域网地址。';;
    23) speak_cascade_notice '无法连接级联服务端，请检查路由器服务状态和网络连接。';;
    24) speak_cascade_notice '流式级联客户端组件初始化失败，请检查音箱存储空间或重新上传脚本。';;
    *) log "[警告] 流式级联会话管理返回状态 $result"
       speak_cascade_notice '流式级联连接异常断开，请检查网络或服务端状态。';;
  esac
  return 0
}

resident_cleanup() {
  trap - EXIT
  [ -n "$WARMUP_PID" ] && { kill -TERM "$WARMUP_PID" 2>/dev/null; wait "$WARMUP_PID" 2>/dev/null; }
  [ -n "$SPID" ] && { kill -TERM "$SPID" 2>/dev/null; wait "$SPID"; }
  rm -f "$WWEV"
  :
}

[ -x "$XA/session-run" ] && [ -x "$XA/processed-mic-read" ] || { log '固件缺少会话管理或麦克风组件'; exit 2; }
if [ "${1:-}" != --session-worker ]; then
  ensure_install || { log '安装失败：请检查 DATA 剩余空间及安装文件权限'; exit 2; }
fi

case "${1:-}" in
  --session-worker) worker; exit $?;;
  --wakeup) [ "$#" -le 3 ] || exit 2; local_session "${2:-}" "${3:-}"; exit $?;;
  '') ;;
  *) log '不支持的参数'; exit 2;;
esac

exec 8>/tmp/lx06-cs-resident.lock
flock -n 8 || exit 0
trap resident_cleanup EXIT
trap 'exit 0' TERM INT
rm -f "$WWEV"
log '[成功] 流式级联常驻已就绪，等待本地唤醒或小爱通道唤醒'
cascade_warmup_greeting

while :; do
  if [ -s "$WWEV" ]; then
    IFS=' ' read -r word score stamp ticket extra < "$WWEV" || :
    rm -f "$WWEV"
    read -r uptime rest < /proc/uptime
    case "$stamp" in ''|*[!0-9.]*) stamp=0;; esac
    if [ -n "$word" ] && [ "${uptime%%.*}" -ge "${stamp%%.*}" ] &&
       [ "$(( ${uptime%%.*} - ${stamp%%.*} ))" -le 3 ]; then
      [ -n "$extra" ] || local_session "$word" "$ticket"
    else
      log '[信息] 丢弃过期本地唤醒事件'
    fi
  elif [ -x /usr/lib/lx06/account-wait ]; then
    /usr/lib/lx06/account-wait --wait-event "$WWEV"
    _wrc=$?
    [ "$_wrc" -eq 130 ] && exit 0
    [ "$_wrc" -eq 0 ] || sleep .1
  else
    sleep .1
  fi
done
exit $?

# LX06-GZIP-BEGIN client
__CLIENT_PAYLOAD__
# LX06-GZIP-END client
