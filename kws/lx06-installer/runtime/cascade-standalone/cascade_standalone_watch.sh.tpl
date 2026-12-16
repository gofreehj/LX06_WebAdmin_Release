#!/bin/sh
# LX06-LOG-NAME: 流式级联(独立版)
# LX06-SCRIPT-VERSION: V20261216-rc158
# LX06-RUN: root
# LX06-RESIDENT: on
# LX06-INSTALL: root
# LX06-AUDIO-MODE: cloud-e2e
# LX06-LOCALWAKEUP: on
# LX06-LOCAL-ADMISSION: epoch-v1
# LX06-OFFICIALWAKEUP: on
# 小爱通道唤醒词=打开独立级联,召唤独立级联
# 日志直接输出到 stdout/stderr，固件自动收集并限制为 256 KiB，点击“日志”即可查看。
# WEBD-UNINSTALL-TIMEOUT: 30
# 用户设置：Web88 → 本脚本“扩展”。已保存的设置优先于脚本默认值，上传新版保留。
# LX06-RELEASE: V20261216-rc158
# LX06-SETTINGS: official_wake
# LX06-SESSION-MANAGED: on
# LX06-EXTENSION-BEGIN
# {"version":1,"title":"流式级联 · LX06 独立版","description":"无需 AX5，音箱本机直连 ASR + LLM + TTS（纯 C11 全双工轻量实现，闲时零内存占用）。支持打断词/人声打断、回声抑制、换气时间及本机 MCP 扩展。","load":"load","fields":[{"name":"CS_ASR_PROVIDER","label":"ASR 协议","type":"select","options":["volc_sauc","openai_http"],"optionLabels":["火山流式 ASR 2.0（推荐）","OpenAI 兼容 HTTP ASR"],"env":"CS_ASR_PROVIDER","default":"volc_sauc"},{"name":"CS_ASR_URL","label":"ASR 接口地址","type":"text","maxBytes":256,"env":"CS_ASR_URL","default":"wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async"},{"name":"CS_ASR_API_KEY","label":"ASR API Key（留空保留原值）","type":"password","maxBytes":256,"env":"CS_ASR_API_KEY"},{"name":"CS_ASR_MODEL","label":"ASR 模型 / Resource ID","type":"text","maxBytes":96,"env":"CS_ASR_MODEL","default":"volc.seedasr.sauc.duration"},{"name":"CS_LLM_BASE_URL","label":"LLM Base URL","type":"text","maxBytes":256,"env":"CS_LLM_BASE_URL","default":"https://ark.cn-beijing.volces.com/api/v3"},{"name":"CS_LLM_API_KEY","label":"LLM API Key（留空保留原值）","type":"password","maxBytes":256,"env":"CS_LLM_API_KEY"},{"name":"CS_LLM_MODEL","label":"LLM 模型名称","type":"text","maxBytes":96,"env":"CS_LLM_MODEL","default":"doubao-seed-2-0-lite-260215"},{"name":"CS_TTS_PROVIDER","label":"TTS 协议","type":"select","options":["volc_bidi","openai_http"],"optionLabels":["火山双向流式 TTS 3.0（推荐）","OpenAI 兼容 HTTP TTS"],"env":"CS_TTS_PROVIDER","default":"volc_bidi"},{"name":"CS_TTS_URL","label":"TTS 接口地址","type":"text","maxBytes":256,"env":"CS_TTS_URL","default":"wss://openspeech.bytedance.com/api/v3/tts/bidirection"},{"name":"CS_TTS_API_KEY","label":"TTS API Key（留空复用 ASR）","type":"password","maxBytes":256,"env":"CS_TTS_API_KEY"},{"name":"CS_TTS_MODEL","label":"TTS 模型 / Resource ID","type":"text","maxBytes":96,"env":"CS_TTS_MODEL","default":"seed-tts-2.0"},{"name":"CS_TTS_VOICE","label":"TTS 音色名称","type":"text","maxBytes":128,"env":"CS_TTS_VOICE","default":"zh_female_vv_uranus_bigtts"},{"name":"CS_BARGE_ANY","label":"打断方式","type":"select","options":["0","1"],"optionLabels":["打断词","人声"],"widget":"segments","env":"CS_BARGE_ANY","default":"0"},{"name":"CS_BARGE_RMS","label":"打断音量门槛","type":"number","widget":"slider","min":400,"max":8000,"step":20,"precision":0,"center":760,"env":"CS_BARGE_RMS","default":"760"},{"name":"CS_ECHO_PROTECTION","label":"回声保护","type":"select","widget":"segments","options":["0","1"],"optionLabels":["标准","增强"],"env":"CS_ECHO_PROTECTION","default":"0"},{"name":"CS_INTERRUPT","label":"打断词","type":"text","format":"words","env":"CS_INTERRUPT","default":"等一下,等等,停一下,你说的不对,你说得不对"},{"name":"CS_GOODBYE","label":"结束词","type":"text","format":"words","env":"CS_GOODBYE","default":"再见,拜拜,退下,结束对话"},{"name":"CS_LISTEN_PAUSE_MS","label":"预留换气时间","type":"select","options":["0","1000","1500","2000","3000","4000","5000","8000"],"optionLabels":["关闭（自动断句）","1 秒","1.5 秒","2 秒","3 秒","4 秒","5 秒","8 秒"],"env":"CS_LISTEN_PAUSE_MS","default":"0"},{"name":"CS_LISTEN_END_WORD","label":"换气结束词","type":"text","placeholder":"留空关闭","maxBytes":64,"env":"CS_LISTEN_END_WORD","default":"请回答"},{"name":"MODEL_GREETING","label":"唤醒后问候语（本机缓存零延迟）","type":"text","maxBytes":240,"env":"MODEL_GREETING","default":"我在呢，请说。"},{"name":"official_wake","label":"小爱通道词（留空关闭）","type":"text","format":"aliases","default":"打开独立级联,召唤独立级联"},{"name":"CS_SYSTEM_PROMPT","label":"系统提示词（留空用默认口语风格）","type":"textarea","maxBytes":512,"env":"CS_SYSTEM_PROMPT"},{"name":"CS_MCP_SCRIPTS","label":"MCP 扩展","type":"textarea","env":"CS_MCP_SCRIPTS","default":"[{\"id\":\"row_1\",\"fields\":{\"script\":\"time_mcp.sh\"}},{\"id\":\"row_2\",\"fields\":{\"script\":\"weather_mcp.sh\"}},{\"id\":\"row_3\",\"fields\":{\"script\":\"news_mcp.sh\"}},{\"id\":\"row_4\",\"fields\":{\"script\":\"mijia_mcp.sh\"}},{\"id\":\"row_5\",\"fields\":{\"script\":\"online_music_mcp.sh\"}},{\"id\":\"row_6\",\"fields\":{\"script\":\"kids_story_mcp.sh\"}}]","maxBytes":2048},{"name":"CS_MCP_CATALOG","label":"可用的 MCP 脚本","type":"select","default":"mijia_mcp.sh","options":["time_mcp.sh","weather_mcp.sh","news_mcp.sh","mijia_mcp.sh","online_music_mcp.sh","kids_story_mcp.sh"],"dynamic":true,"maxBytes":64},{"name":"CS_INPUT_GAIN_DB","label":"声音增益（0.0 dB 无增益）","type":"number","widget":"slider","min":-12,"max":12,"step":0.5,"precision":1,"center":0,"unit":"dB","env":"CS_INPUT_GAIN_DB","default":"0.0"},{"name":"CS_IDLE_SECONDS","label":"无交互退出时间（秒，0 禁用）","type":"number","min":0,"max":3600,"format":"integer","env":"CS_IDLE_SECONDS","default":"120","group":"高级设置"},{"name":"CS_MAX_SECONDS","label":"最长会话时间（秒）","type":"number","min":30,"max":86400,"format":"integer","env":"CS_MAX_SECONDS","default":"900","group":"高级设置"},{"name":"CS_TRACE_ASR","label":"识别调试日志（含控制词/回声）","type":"select","options":["0","1"],"widget":"switch","env":"CS_TRACE_ASR","default":"0","group":"高级设置"}],"actions":[{"id":"load","label":"读取当前配置","fields":[]},{"id":"verify","label":"测试云端连接并保存","fields":["CS_ASR_PROVIDER","CS_ASR_URL","CS_ASR_API_KEY","CS_ASR_MODEL","CS_LLM_BASE_URL","CS_LLM_API_KEY","CS_LLM_MODEL","CS_TTS_PROVIDER","CS_TTS_URL","CS_TTS_API_KEY","CS_TTS_MODEL","CS_TTS_VOICE","CS_BARGE_ANY","CS_BARGE_RMS","CS_ECHO_PROTECTION","CS_INTERRUPT","CS_GOODBYE","CS_LISTEN_PAUSE_MS","CS_LISTEN_END_WORD","MODEL_GREETING","official_wake","CS_SYSTEM_PROMPT","CS_MCP_SCRIPTS","CS_INPUT_GAIN_DB","CS_IDLE_SECONDS","CS_MAX_SECONDS","CS_TRACE_ASR"]},{"id":"save","label":"保存设置","fields":["CS_ASR_PROVIDER","CS_ASR_URL","CS_ASR_API_KEY","CS_ASR_MODEL","CS_LLM_BASE_URL","CS_LLM_API_KEY","CS_LLM_MODEL","CS_TTS_PROVIDER","CS_TTS_URL","CS_TTS_API_KEY","CS_TTS_MODEL","CS_TTS_VOICE","CS_BARGE_ANY","CS_BARGE_RMS","CS_ECHO_PROTECTION","CS_INTERRUPT","CS_GOODBYE","CS_LISTEN_PAUSE_MS","CS_LISTEN_END_WORD","MODEL_GREETING","official_wake","CS_SYSTEM_PROMPT","CS_MCP_SCRIPTS","CS_INPUT_GAIN_DB","CS_IDLE_SECONDS","CS_MAX_SECONDS","CS_TRACE_ASR"]}],"conditions":[{"id":"keyword-mode","source":"settings.CS_BARGE_ANY","equals":"0"},{"id":"human-mode","source":"settings.CS_BARGE_ANY","equals":"1"},{"id":"pause-enabled","source":"settings.CS_LISTEN_PAUSE_MS","notEquals":"0"}],"visibility":[{"target":"fields.CS_INTERRUPT","conditions":["keyword-mode"]},{"target":"fields.CS_BARGE_RMS","conditions":["human-mode"]},{"target":"fields.CS_ECHO_PROTECTION","conditions":["human-mode"]},{"target":"fields.CS_LISTEN_END_WORD","conditions":["pause-enabled"]},{"target":"fields.CS_MCP_CATALOG","conditions":["keyword-mode","human-mode"]}],"flow":{"initial":"connect","steps":[{"id":"connect","title":"配置 ASR / LLM / TTS","fields":["CS_ASR_PROVIDER","CS_ASR_URL","CS_ASR_API_KEY","CS_ASR_MODEL","CS_LLM_BASE_URL","CS_LLM_API_KEY","CS_LLM_MODEL","CS_TTS_PROVIDER","CS_TTS_URL","CS_TTS_API_KEY","CS_TTS_MODEL","CS_TTS_VOICE"],"actions":["verify","save"],"description":"填写火山或 OpenAI 兼容 ASR/LLM/TTS API Key，测试通过后自动保存并进入完整设置。"},{"id":"configure","title":"对话与本机 MCP 设置","fields":["CS_BARGE_ANY","CS_BARGE_RMS","CS_ECHO_PROTECTION","CS_INTERRUPT","CS_GOODBYE","CS_LISTEN_PAUSE_MS","CS_LISTEN_END_WORD","MODEL_GREETING","official_wake","CS_SYSTEM_PROMPT","CS_MCP_SCRIPTS","CS_MCP_CATALOG","CS_INPUT_GAIN_DB","CS_ASR_PROVIDER","CS_ASR_URL","CS_ASR_API_KEY","CS_ASR_MODEL","CS_LLM_BASE_URL","CS_LLM_API_KEY","CS_LLM_MODEL","CS_TTS_PROVIDER","CS_TTS_URL","CS_TTS_API_KEY","CS_TTS_MODEL","CS_TTS_VOICE","CS_IDLE_SECONDS","CS_MAX_SECONDS","CS_TRACE_ASR"],"actions":["save","verify"],"description":"本机全双工直连云端流式级联，支持打断词/人声打断、回声保护、换气时间与本机 MCP 扩展。"}]},"row_types":[{"id":"local_mcp","fields":[{"name":"script","label":"MCP 扩展模块","type":"text","required":true,"maxBytes":64,"options_source":"CS_MCP_CATALOG"}]}],"repeat_inputs":[{"id":"CS_MCP_SCRIPTS","row_type":"local_mcp","minRows":0,"maxRows":8,"display_field":"script"}]}
# LX06-EXTENSION-END

export CS_ASR_PROVIDER='volc_sauc'
export CS_ASR_URL='wss://openspeech.bytedance.com/api/v3/sauc/bigmodel_async'
export CS_ASR_API_KEY=''
export CS_ASR_MODEL='volc.seedasr.sauc.duration'
export CS_LLM_BASE_URL='https://ark.cn-beijing.volces.com/api/v3'
export CS_LLM_API_KEY=''
export CS_LLM_MODEL='doubao-seed-2-0-lite-260215'
export CS_LLM_EXTRA_BODY='{"thinking":{"type":"disabled"}}'
export CS_TTS_PROVIDER='volc_bidi'
export CS_TTS_URL='wss://openspeech.bytedance.com/api/v3/tts/bidirection'
export CS_TTS_API_KEY=''
export CS_TTS_MODEL='seed-tts-2.0'
export CS_TTS_VOICE='zh_female_vv_uranus_bigtts'
export CS_BARGE_ANY='0'
export CS_BARGE_RMS='760'
export CS_ECHO_PROTECTION='0'
export CS_INTERRUPT='等一下,等等,停一下,你说的不对,你说得不对'
export CS_GOODBYE='再见,拜拜,退下,结束对话'
export CS_LISTEN_PAUSE_MS='0'
export CS_LISTEN_END_WORD='请回答'
export MODEL_GREETING='我在呢，请说。'
export CS_SYSTEM_PROMPT=''
export CS_INPUT_GAIN_DB='0.0'
export CS_PLAYBACK='1'
export CS_PLAYBACK_TAIL_MUTE_MS='500'
export CS_IDLE_SECONDS='120'
export CS_MAX_SECONDS='900'
export CS_ALSA_DEVICE='notify'
export CS_TRACE_ASR='0'
if [ "${CS_MCP_SCRIPTS+x}" != x ]; then
  export CS_MCP_SCRIPTS='[{"id":"row_1","fields":{"script":"time_mcp.sh"}},{"id":"row_2","fields":{"script":"weather_mcp.sh"}},{"id":"row_3","fields":{"script":"news_mcp.sh"}},{"id":"row_4","fields":{"script":"mijia_mcp.sh"}},{"id":"row_5","fields":{"script":"online_music_mcp.sh"}},{"id":"row_6","fields":{"script":"kids_story_mcp.sh"}}]'
fi

BASE=/data/lx06/cascade-standalone
APPS_DIR=/data/lx06/apps
BIN=$BASE/cascade-standalone
XA=/usr/lib/lx06/xiaoai
SETTINGS=/usr/lib/lx06/script-settings
WWEV=/tmp/lx06-wake-cascade_standalone_watch.sh.event
CLIENT_SHA='__CLIENT_SHA256__'
SPID=
WARMUP_PID=

log() { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*"; }

# Extend the effective exit-word list in memory. Keep saved settings unchanged.
lx06_add_dialogue_end() {
  _lx06_end_words=$1
  if printf '%s\n' "$1" | sed 's/，/,/g;s/、/,/g' | tr ',;\r' '\n' |
      sed 's/^[[:blank:]]*//;s/[[:blank:]]*$//' | grep -Fxq '结束对话'; then
    return 0
  fi
  _lx06_end_words=${1:+$1,}结束对话
  if [ -n "${2:-}" ] && [ "$(printf %s "$_lx06_end_words" | wc -c)" -gt "$2" ]; then
    _lx06_end_words=$1
  fi
}

# Apply the same fallback end word to the settings shown by Web88.
lx06_dialogue_end_web() (
  _lx06_key=$1 _lx06_values=$2
  _lx06_value=$(printf '%s' "$_lx06_values" | /usr/bin/lx06-model-tool get "$_lx06_key" 2>/dev/null || :)
  lx06_add_dialogue_end "$_lx06_value" "$3"
  if [ "$_lx06_end_words" = "$_lx06_value" ]; then
    printf '%s\n' "$_lx06_values"
    return
  fi
  set +u
  . /usr/share/libubox/jshn.sh
  json_load "$_lx06_values" || return 1
  json_get_type _lx06_type "$_lx06_key" && [ "$_lx06_type" = string ] || { printf '%s\n' "$_lx06_values"; return; }
  _json_get_var _lx06_root JSON_CUR
  _json_set_var "${_lx06_root}_$_lx06_key" "$_lx06_end_words"
  json_dump
)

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

cascade_key_status() {
  "$SETTINGS" run "$0" /bin/sh -c '
    _s=
    [ -n "${CS_LLM_API_KEY:-}" ] && _s="LLM已存" || _s="LLM未存"
    [ -n "${CS_ASR_API_KEY:-}" ] && _s="${_s}/ASR已存" || _s="${_s}/ASR未存"
    if [ -n "${CS_TTS_API_KEY:-}" ]; then
      _s="${_s}/TTS已存"
    elif [ -n "${CS_ASR_API_KEY:-}" ]; then
      _s="${_s}/TTS复用ASR"
    else
      _s="${_s}/TTS未存"
    fi
    printf "%s" "$_s"
  ' 2>/dev/null || :
}

cascade_setup_step() {
  if "$SETTINGS" run "$0" /bin/sh -c 'test -n "${CS_LLM_API_KEY:-}"' >/dev/null 2>&1; then
    printf '%s' configure
  else
    printf '%s' connect
  fi
}

cascade_setup_event() {
  _cfg=$("$SETTINGS" show "$0") || { printf '%s\n' "$_cfg"; return 1; }
  _vals=$(printf '%s' "$_cfg" | /usr/bin/lx06-model-tool get values) || return 1
  _vals=$(lx06_dialogue_end_web CS_GOODBYE "$_vals" "") || return 1
  _cat=$(cascade_mcp_catalog_json)
  _msg=$(printf '%s' "$2" | tr -d '"\\\r\n\t')
  printf '{"step":"%s","message":"%s","options":{"CS_MCP_CATALOG":%s},"values":%s}\n' "$1" "$_msg" "$_cat" "$_vals"
}

cascade_setup_save() {
  _mode=$1
  _step=$(cascade_setup_step)
  _req=$(cat) || return 2
  _fields=$(printf '%s' "$_req" | /usr/bin/lx06-model-tool get values) || return 2
  if [ "$_mode" = verify ]; then
    ensure_install || {
      cascade_setup_event "$_step" '客户端解包失败，请检查 DATA 剩余空间或先在脚本维护中启动本脚本。'
      return 1
    }
    LX06_P_ASR_PROV=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_ASR_PROVIDER) || return 2
    LX06_P_ASR_URL=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_ASR_URL) || return 2
    LX06_P_ASR_KEY=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_ASR_API_KEY) || return 2
    LX06_P_ASR_MOD=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_ASR_MODEL) || return 2
    LX06_P_LLM_URL=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_LLM_BASE_URL) || return 2
    LX06_P_LLM_KEY=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_LLM_API_KEY) || return 2
    LX06_P_LLM_MOD=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_LLM_MODEL) || return 2
    LX06_P_TTS_PROV=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_TTS_PROVIDER) || return 2
    LX06_P_TTS_URL=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_TTS_URL) || return 2
    LX06_P_TTS_KEY=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_TTS_API_KEY) || return 2
    LX06_P_TTS_MOD=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get CS_TTS_MODEL) || return 2
    export LX06_P_ASR_PROV LX06_P_ASR_URL LX06_P_ASR_KEY LX06_P_ASR_MOD
    export LX06_P_LLM_URL LX06_P_LLM_KEY LX06_P_LLM_MOD
    export LX06_P_TTS_PROV LX06_P_TTS_URL LX06_P_TTS_KEY LX06_P_TTS_MOD
    _probe_rc=0
    _probe_err=$(LD_LIBRARY_PATH=/usr/lib GLIBC_TUNABLES=glibc.pthread.rseq=0 "$SETTINGS" run "$0" /bin/sh -c '
      [ -z "$LX06_P_ASR_PROV" ] || export CS_ASR_PROVIDER="$LX06_P_ASR_PROV"
      [ -z "$LX06_P_ASR_URL" ]  || export CS_ASR_URL="$LX06_P_ASR_URL"
      [ -z "$LX06_P_ASR_KEY" ]  || export CS_ASR_API_KEY="$LX06_P_ASR_KEY"
      [ -z "$LX06_P_ASR_MOD" ]  || export CS_ASR_MODEL="$LX06_P_ASR_MOD"
      [ -z "$LX06_P_LLM_URL" ]  || export CS_LLM_BASE_URL="$LX06_P_LLM_URL"
      [ -z "$LX06_P_LLM_KEY" ]  || export CS_LLM_API_KEY="$LX06_P_LLM_KEY"
      [ -z "$LX06_P_LLM_MOD" ]  || export CS_LLM_MODEL="$LX06_P_LLM_MOD"
      [ -z "$LX06_P_TTS_PROV" ] || export CS_TTS_PROVIDER="$LX06_P_TTS_PROV"
      [ -z "$LX06_P_TTS_URL" ]  || export CS_TTS_URL="$LX06_P_TTS_URL"
      [ -z "$LX06_P_TTS_KEY" ]  || export CS_TTS_API_KEY="$LX06_P_TTS_KEY"
      [ -z "$LX06_P_TTS_MOD" ]  || export CS_TTS_MODEL="$LX06_P_TTS_MOD"
      exec "$1" --check
    ' probe "$BIN" 2>&1 >/dev/null) || _probe_rc=$?
    unset LX06_P_ASR_PROV LX06_P_ASR_URL LX06_P_ASR_KEY LX06_P_ASR_MOD
    unset LX06_P_LLM_URL LX06_P_LLM_KEY LX06_P_LLM_MOD
    unset LX06_P_TTS_PROV LX06_P_TTS_URL LX06_P_TTS_KEY LX06_P_TTS_MOD
    _probe_err=$(printf '%s' "$_probe_err" | tr -d '"\\\r\n\t' | head -c 120)
    _kst=$(cascade_key_status)
    case "$_probe_rc" in
      0) ;;
      2) cascade_setup_event "$_step" "LLM 鉴权失败（${_probe_err:-HTTP 401/403}），配置未覆盖；请重新填入 LLM API Key（已存：${_kst}）。"; return 1;;
      3) cascade_setup_event "$_step" "缺少 LLM 配置（${_probe_err:-URL/Key/Model}），配置未覆盖。注意：网页提交后会清空密码框，请重新填入 API Key 后再点测试或先点「保存设置」（当前：${_kst}）。"; return 1;;
      4) cascade_setup_event "$_step" "LLM 接口连接失败（${_probe_err:-network/http}），配置未覆盖；请检查 Base URL 与模型名（当前：${_kst}）。"; return 1;;
      5) cascade_setup_event "$_step" "ASR 握手验证失败（${_probe_err:-ws/http}），配置未覆盖；请核对 ASR 地址与 API Key（当前：${_kst}）。"; return 1;;
      6) cascade_setup_event "$_step" "TTS 握手验证失败（${_probe_err:-ws/http}），配置未覆盖；请核对 TTS 地址与 API Key（当前：${_kst}）。"; return 1;;
      *) cascade_setup_event "$_step" "云端连通性测试失败（rc=${_probe_rc} ${_probe_err}），配置未覆盖（当前：${_kst}）。"; return 1;;
    esac
  fi
  if ! _saved=$(printf '{"action":"save","values":%s}\n' "$_fields" | "$SETTINGS" save "$0"); then
    printf '%s\n' "$_saved"
    return 2
  fi
  _kst=$(cascade_key_status)
  _next_step=$(cascade_setup_step)
  [ ! -d "$BASE" ] || [ "$_next_step" != configure ] || : > "$BASE/.configured" 2>/dev/null || :
  _gtip=
  _gwant=$(printf '%s' "$_fields" | /usr/bin/lx06-model-tool get MODEL_GREETING 2>/dev/null || :)
  if [ -n "$_gwant" ]; then
    _gcache="/data/lx06/greetings/${0##*/}/greeting.cache"
    _ghave=
    [ ! -f "$_gcache" ] || _ghave=$(dd if="$_gcache" bs=241 count=1 2>/dev/null | tr -d '\0')
    [ "$_ghave" = "$_gwant" ] || _gtip='（问候语缓存待更新，可点「重新生成问候」立即生效）'
  fi
  if [ "$_mode" = verify ]; then
    cascade_setup_event "$_next_step" "云端 ASR/LLM/TTS 验证通过，配置已保存（${_kst}）。${_gtip}"
  else
    cascade_setup_event "$_next_step" "LX06 独立级联设置已保存（${_kst}）。${_gtip}"
  fi
  return 0
}

if [ "${1:-}" = --web-action ]; then
  case "${2:-}" in
    load) _kst=$(cascade_key_status); cascade_setup_event "$(cascade_setup_step)" "密钥状态：${_kst}"; exit $?;;
    save|verify) cascade_setup_save "$2"; exit $?;;
    *) exit 2;;
  esac
fi

if [ "${1:-}" = --uninstall ]; then
  "$SETTINGS" forget "$0" || exit 2
  rm -rf "$BASE" "/data/lx06/greetings/${0##*/}" /tmp/lx06-css-session.*
  rm -f "$WWEV" /tmp/lx06-css-resident.lock
  exit 0
fi

[ "$(id -u)" = 0 ] || { log '请以 root 运行'; exit 2; }

cascade_warmup_greeting() {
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
  ensure_install || { log '[错误] 独立级联客户端解压或校验失败，请检查 DATA 空间与脚本完整性'; return 24; }
  SESSION=/tmp/lx06-css-session.$$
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
  trap 'exit 0' TERM INT
  mkfifo "$FIFO" || return 2
  export CS_MIC_FIFO="$FIFO" CS_APPS_DIR="$APPS_DIR" LX06_SCRIPT_ID="${0##*/}" LD_LIBRARY_PATH=/usr/lib
  GLIBC_TUNABLES=glibc.pthread.rseq=0 "$XA/processed-mic-read" --name "css-$$" --ready-file "$SESSION/ready" > "$FIFO" 2>/dev/null &
  LT=$!
  GLIBC_TUNABLES=glibc.pthread.rseq=0 "$SETTINGS" run "$0" /bin/sh -c '
    if [ "${CS_BARGE_ANY:-0}" = 1 ]; then export CS_INTERRUPT=""; fi
    if printf "%s" "${CS_MCP_SCRIPTS:-}" | jsonfilter -e "@[*].fields.script" 2>/dev/null | grep -Fxq weather_mcp.sh; then
      city=$(/usr/lib/lx06/script-settings show /data/lx06/apps/weather_mcp.sh 2>/dev/null |
        /usr/bin/lx06-model-tool get values | /usr/bin/lx06-model-tool get weather_city) || city=
      if [ -n "$city" ]; then
        _base_prompt=${CS_SYSTEM_PROMPT:-你是运行在小爱音箱上的语音助手。请用自然口语化的中文简洁回答，控制在1到3句话内，不要使用Markdown、列表符号或网址。若用户输入残缺或语义不明，不要猜测也不要调用任何控制工具，请直接礼貌反问确认。}
        export CS_SYSTEM_PROMPT="${_base_prompt} 用户问今天天气怎么样或本地天气时，当前默认城市是「${city}」。立即调用 self_weather_query，query 填「${city}」，根据工具结果播报。用户指定其他城市时用用户说的城市。"
      fi
    fi
    lx06_add_dialogue_end() {
      _lx06_end_words=$1
      if printf "%s\n" "$1" | sed "s/，/,/g;s/、/,/g" | tr ",;\r" "\n" |
          sed "s/^[[:blank:]]*//;s/[[:blank:]]*$//" | grep -Fxq "结束对话"; then
        return 0
      fi
      _lx06_end_words=${1:+$1,}结束对话
    }
    lx06_add_dialogue_end "${CS_GOODBYE-再见,拜拜,退下,结束对话}"
    export CS_GOODBYE="$_lx06_end_words"
    exec "$1"
  ' cascade-standalone "$BIN" &
  LC=$!
  log "[信息] 已唤醒独立流式级联，开始对话（worker=$$ client=$LC）"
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
    log '[信息] 独立流式级联本次对话已结束'
    return 0
  fi
  log "[警告] 独立流式级联会话异常结束（退出码 $result）"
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
      exec "$1/session-run" run-local cascade_standalone_watch.sh "$4" "$5" sh "$2" --session-worker
    fi
    exec "$1/session-run" run cascade_standalone_watch.sh sh "$2" --session-worker
  ' lx06 "$XA" "$0" "${1:-}" "$epoch" "$expires" &
  SPID=$!
  wait "$SPID"; result=$?; SPID=
  case "$result" in
    0|75|124|130|143) ;;
    3) speak_cascade_notice '独立流式级联缺少大模型密钥配置，请到管理页面脚本扩展中完成配置。';;
    21) speak_cascade_notice '独立流式级联麦克风通道打开失败，请稍后重试。';;
    24) speak_cascade_notice '独立流式级联客户端组件初始化失败，请检查音箱存储空间或重新上传脚本。';;
    *) log "[警告] 独立流式级联会话管理返回状态 $result"
       speak_cascade_notice '独立流式级联对话异常结束，请检查网络或密钥配置。';;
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

exec 8>/tmp/lx06-css-resident.lock
flock -n 8 || exit 0
trap resident_cleanup EXIT
trap 'exit 0' TERM INT
rm -f "$WWEV"
log '[成功] 独立流式级联常驻已就绪，等待本地唤醒或小爱通道唤醒'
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
