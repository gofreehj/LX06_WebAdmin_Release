#!/usr/bin/env python3
"""Cross-platform (macOS/Linux) semantic patcher for LX06 online_music_mcp.sh and news_mcp.sh.

Mirrors patchers/music/patch-online-music.ps1 and patchers/news/patch-news.ps1
byte-for-byte in behavior while sharing patchers/music/modules/qishui.sh and
patchers/news/modules/plus.sh.
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import subprocess
import sys
from pathlib import Path


def read_utf8_lf(path: Path) -> str:
    if not path.is_file():
        raise RuntimeError(f"输入文件不存在: {path}")
    data = path.read_bytes()
    if data.startswith(b"\xef\xbb\xbf"):
        text = data[3:].decode("utf-8")
    else:
        text = data.decode("utf-8")
    return text.replace("\r\n", "\n").replace("\r", "\n")


def write_utf8_lf(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    normalized = content.replace("\r\n", "\n").replace("\r", "\n")
    path.write_bytes(normalized.encode("utf-8"))


def assert_no_bom_no_cr(path: Path) -> None:
    data = path.read_bytes()
    if data.startswith(b"\xef\xbb\xbf"):
        raise RuntimeError(f"编码校验失败（含 UTF-8 BOM）: {path}")
    if b"\r" in data:
        raise RuntimeError(f"换行校验失败（含 CR/CRLF）: {path}")


def exact_replace(text: str, target: str, replacement: str, hook_name: str) -> str:
    t = target.replace("\r\n", "\n")
    r = replacement.replace("\r\n", "\n")
    idx = text.find(t)
    if idx < 0:
        preview = " | ".join(t.split("\n")[:2])
        if len(preview) > 120:
            preview = preview[:120] + "..."
        raise RuntimeError(
            f"[Hook 失效: {hook_name}] 未匹配到目标锚点（官方脚本可能已重构该处）。锚点预览: {preview}"
        )
    if text.find(t, idx + 1) >= 0:
        raise RuntimeError(f"[Hook 歧义: {hook_name}] 目标锚点出现多次，为防止误改已中止。")
    return text[:idx] + r + text[idx + len(t) :]


def regex_single_replace(text: str, pattern: str, replacement, hook_name: str) -> str:
    matches = list(re.finditer(pattern, text, re.MULTILINE))
    if len(matches) == 0:
        raise RuntimeError(f"[Hook 失效: {hook_name}] 正则锚点未命中: {pattern}")
    if len(matches) > 1:
        raise RuntimeError(f"[Hook 歧义: {hook_name}] 正则锚点命中 {len(matches)} 次，已中止: {pattern}")
    m = matches[0]
    expanded = replacement(m) if callable(replacement) else m.expand(replacement)
    return text[: m.start()] + expanded + text[m.end() :]


def assert_lx06_script_version(version: str) -> None:
    if len(version) < 13 or len(version) > 20:
        raise RuntimeError(f"LX06-SCRIPT-VERSION 长度不合规（需 13..20 字符）: '{version}'")
    m = re.match(r"^V(\d{4})(\d{2})(\d{2})-(rc|sh)([1-9]\d*)$", version)
    if not m:
        raise RuntimeError(
            f"LX06-SCRIPT-VERSION 格式不合规（webd 仅识别 VYYYYMMDD-(rc|sh)<正整数>）: '{version}'"
        )
    y, mo, d = int(m.group(1)), int(m.group(2)), int(m.group(3))
    try:
        datetime.date(y, mo, d)
    except ValueError as exc:
        raise RuntimeError(f"LX06-SCRIPT-VERSION 日期非法: '{version}'") from exc


def update_script_version_header(text: str, patch_tag: str) -> tuple[str, str, str]:
    m = re.search(r"^# LX06-SCRIPT-VERSION: ([^\n]+)$", text, re.MULTILINE)
    if not m:
        raise RuntimeError("未找到 # LX06-SCRIPT-VERSION: 头，无法识别官方版本号。")
    orig_ver = m.group(1).strip()
    vm = re.match(r"^(V\d{8})-(?:rc|sh)([1-9]\d*)$", orig_ver)
    if not vm:
        raise RuntimeError(f"官方版本号 '{orig_ver}' 不符合 VYYYYMMDD-rcN 格式，无法生成合规补丁版本号。")
    new_ver = f"{vm.group(1)}-sh{vm.group(2)}"
    assert_lx06_script_version(new_ver)
    patch_full = f"{orig_ver}-{patch_tag}"
    repl = f"# LX06-SCRIPT-VERSION: {new_ver}\n# LX06-PATCH-TAG: {patch_full}"
    updated = text[: m.start()] + repl + text[m.end() :]
    return updated, orig_ver, new_ver


def assert_lx06_extension_schema(json_text: str, schema: dict) -> None:
    byte_len = len(json_text.encode("utf-8"))
    if byte_len > 16384:
        raise RuntimeError(f"扩展配置 JSON 超过固件 EXT_CAP (16384 字节) 上限: 当前 {byte_len} 字节")
    fields = schema.get("fields") or []
    if len(fields) > 28:
        raise RuntimeError(f"扩展配置 fields 超过固件 EXT_FIELDS (28) 上限: 当前 {len(fields)}")
    for f in fields:
        n_len = len(str(f.get("name", "")).encode("utf-8"))
        if n_len == 0 or n_len > 32:
            raise RuntimeError(f"扩展字段名长度超限 (1..32): {f.get('name')} ({n_len} 字节)")
    actions = schema.get("actions") or []
    if len(actions) > 12:
        raise RuntimeError(f"扩展配置 actions 超过固件 EXT_ACTIONS (12) 上限: 当前 {len(actions)}")
    for a in actions:
        a_len = len(str(a.get("id", "")).encode("utf-8"))
        if a_len == 0 or a_len > 32:
            raise RuntimeError(f"扩展动作 ID 长度超限 (1..32): {a.get('id')} ({a_len} 字节)")


def update_lx06_extension_json(text: str, transform) -> str:
    pattern = r"^# LX06-EXTENSION-BEGIN\n# (\{[^\n]+\})\n# LX06-EXTENSION-END$"
    matches = list(re.finditer(pattern, text, re.MULTILINE))
    if len(matches) != 1:
        raise RuntimeError(f"LX06-EXTENSION JSON 块匹配异常（期望 1 次，实际 {len(matches)} 次）")
    m = matches[0]
    schema = json.loads(m.group(1))
    new_schema = transform(schema)
    if new_schema is None:
        new_schema = schema
    compact = json.dumps(new_schema, ensure_ascii=False, separators=(",", ":"))
    # Re-parse to guarantee valid JSON
    json.loads(compact)
    assert_lx06_extension_schema(compact, new_schema)
    block = f"# LX06-EXTENSION-BEGIN\n# {compact}\n# LX06-EXTENSION-END"
    return text[: m.start()] + block + text[m.end() :]


def test_shell_syntax(path: Path) -> bool:
    res = subprocess.run(["/bin/sh", "-n", str(path)], capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Shell 语法检查失败 ({path}):\n{res.stderr or res.stdout}")
    return True


def get_script_version_tag(path: Path) -> str:
    text = read_utf8_lf(path)
    m = re.search(r"^# LX06-SCRIPT-VERSION: ([^\n]+)$", text, re.MULTILINE)
    if not m:
        raise RuntimeError(f"未找到 # LX06-SCRIPT-VERSION: 头: {path}")
    ver = m.group(1).strip()
    return re.sub(r"[^A-Za-z0-9._-]", "_", ver)


def find_latest_official_script_dir(repo_root: Path) -> Path | None:
    releases_dir = repo_root / "releases"
    if not releases_dir.is_dir():
        return None
    candidates: list[Path] = []
    for p in releases_dir.rglob("online_music_mcp.sh"):
        parent_name = p.parent.name
        if parent_name == "me-scripts" or re.match(r"^patched(-.+)?$", parent_name):
            continue
        try:
            if "# LX06-QISHUI-FALLBACK: 1" in read_utf8_lf(p):
                continue
        except OSError:
            continue
        candidates.append(p)
    if not candidates:
        return None
    candidates.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    return candidates[0].parent


# ---------------------------------------------------------------------------
# Music Patcher (online_music_mcp.sh)
# ---------------------------------------------------------------------------

def patch_online_music(input_path: Path, output_path: Path, module_path: Path, skip_syntax: bool) -> None:
    raw = read_utf8_lf(input_path)
    qishui_module = read_utf8_lf(module_path).rstrip("\n")

    if not re.search(r"^# LX06-OFFICIAL-MUSIC: 1$", raw, re.MULTILINE):
        raise RuntimeError(f"输入文件不是官方 online_music_mcp.sh（缺少 # LX06-OFFICIAL-MUSIC: 1）: {input_path}")
    if re.search(r"^# LX06-QISHUI-FALLBACK: 1$", raw, re.MULTILINE):
        raise RuntimeError("输入文件已打过汽水补丁（检测到 # LX06-QISHUI-FALLBACK: 1），请传入官方原版 online_music_mcp.sh。")

    payload_marker = "\n# LX06-MUSIC-PAYLOAD-BEGIN\n"
    payload_idx = raw.find(payload_marker)
    if payload_idx < 0:
        raise RuntimeError("未找到内嵌二进制边界标记 (# LX06-MUSIC-PAYLOAD-BEGIN)，官方脚本结构可能已变化。")
    head = raw[:payload_idx]
    tail = raw[payload_idx:]

    head = exact_replace(head, "# LX06-LOG-NAME: 音乐\n", "# LX06-LOG-NAME: 音乐 Plus\n", "header.log_name")
    head, orig_ver, new_ver = update_script_version_header(head, "qishui-pcm")
    head = exact_replace(
        head,
        "# LX06-OFFICIAL-MUSIC-READY: public\n",
        "# LX06-OFFICIAL-MUSIC-READY: public\n# LX06-QISHUI-FALLBACK: 1\n# LX06-MUSIC-MULTI-SOURCE: 1\n",
        "header.markers",
    )

    def transform_music_schema(schema: dict) -> dict:
        schema["title"] = "音乐源自选（B站/抖音/汽水）"
        schema["description"] = (
            f"三源独立开关：①哔哩哔哩（扫码登录，主力推荐）②抖音（登录工具，默认关闭）③汽水音乐（免登录，兜底或单选均可）。"
            f"基于官方 {orig_ver}，保留防断流续播、24种分类纯歌单、下一首/上一首/单曲循环/停止。"
            f"【示例】「播放周杰伦的稻香」「播放热门歌曲」「播放儿歌」「下一首」「单曲循环」「停止播放」。"
        )
        new_fields = []
        replaced_field = False
        for f in schema.get("fields", []):
            if f.get("name") == "music_source_priority":
                replaced_field = True
                new_fields.extend(
                    [
                        {"name": "src_bili", "label": "① 启用 哔哩哔哩（扫码登录，主力推荐）", "type": "checkbox", "widget": "switch", "default": "true"},
                        {"name": "src_douyin", "label": "② 启用 抖音（登录工具，易风控建议默认关闭）", "type": "checkbox", "widget": "switch", "default": "false"},
                        {"name": "src_qishui", "label": "③ 启用 汽水音乐（免登录，兜底或单选均可）", "type": "checkbox", "widget": "switch", "default": "true"},
                        {"name": "source_order", "label": "在线源优先顺序（①②同开时生效）", "type": "select", "options": ["bili_first", "douyin_first"], "optionLabels": ["哔哩哔哩优先", "抖音优先"], "default": "bili_first"},
                    ]
                )
            else:
                new_fields.append(f)
        if not replaced_field:
            raise RuntimeError("[Hook 失效: extension.fields] 官方配置 JSON 中未找到 music_source_priority 字段。")
        schema["fields"] = new_fields

        updated_save = False
        for act in schema.get("actions", []):
            if act.get("id") == "save":
                new_act_fields = []
                replaced_in_save = False
                for fn in act.get("fields", []):
                    if fn == "music_source_priority":
                        replaced_in_save = True
                        new_act_fields.extend(["src_bili", "src_douyin", "src_qishui", "source_order"])
                    else:
                        new_act_fields.append(fn)
                if not replaced_in_save:
                    raise RuntimeError("[Hook 失效: extension.actions.save] save 动作中未找到 music_source_priority。")
                act["fields"] = new_act_fields
                updated_save = True
        if not updated_save:
            raise RuntimeError("[Hook 失效: extension.actions] 未找到 save 动作。")
        return schema

    head = update_lx06_extension_json(head, transform_music_schema)

    head = exact_replace(
        head,
        """music_source_priority_mode() {
    local saved mode
    saved=$(/usr/lib/lx06/script-settings show "$installed_script" 2>/dev/null) || saved=
    mode=$(get "$saved" '@.values.music_source_priority') || mode=
    case "$mode" in
        bili_first|douyin_first|bili_only|douyin_only) printf '%s\\n' "$mode";;
        *) printf '%s\\n' bili_first;;
    esac
}""",
        """# 三源独立勾选读取：src_bili/src_qishui 默认启用，src_douyin 默认关闭（与面板默认值一致）。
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
        printf '%s\\n' "$order"
    elif [ "$bili" = 1 ]; then
        printf '%s\\n' bili_only
    elif [ "$dy" = 1 ]; then
        printf '%s\\n' douyin_only
    else
        printf '%s\\n' bili_only
    fi
}""",
        "source.priority_mode",
    )

    head = exact_replace(
        head,
        """    message="$message ｜ $dy_msg"
    saved=$(/usr/lib/lx06/script-settings show "$installed_script") || return 1""",
        """    if music_src_enabled src_qishui; then
        message="$message ｜ $dy_msg ｜ 汽水音乐：免登录（已启用）"
    else
        message="$message ｜ $dy_msg ｜ 汽水音乐：免登录（已关闭）"
    fi
    saved=$(/usr/lib/lx06/script-settings show "$installed_script") || return 1""",
        "webadmin.status_banner",
    )

    head = exact_replace(
        head,
        """    local is_douyin=0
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
        fi""",
        """    local is_douyin=0 is_qishui=0 qs_info= qs_dur=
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
        fi""",
        "pcm.prepare.detect_and_lookup",
    )

    head = exact_replace(
        head,
        """                done <<DY_ALT_EOF
$addresses
DY_ALT_EOF
            else
                printf 'url = "%s"\\nreferer = "https://www.bilibili.com/video/%s/"\\nuser-agent = "Mozilla/5.0"\\n' "$address" "$id" >"$dir/origin" || return 1""",
        """                done <<DY_ALT_EOF
$addresses
DY_ALT_EOF
            elif [ "$is_qishui" = 1 ]; then
                local qs_cert_line= qs_alt qs_idx=0
                if [ -r /etc/ssl/certs/ca-certificates.crt ]; then
                    qs_cert_line='cacert = "/etc/ssl/certs/ca-certificates.crt"'"$newline"
                fi
                printf 'ipv4\\nhttp1.1\\nnoproxy = "*"\\n%surl = "%s"\\nuser-agent = "%s"\\n' "$qs_cert_line" "$address" "$QS_UA" >"$dir/origin" || return 1
                rm -f "$dir/origin.1" "$dir/origin.2" 2>/dev/null || :
                while IFS= read -r qs_alt; do
                    [ -n "$qs_alt" ] && [ "$qs_alt" != "$address" ] || continue
                    qs_cdn_url "$qs_alt" || continue
                    qs_idx=$((qs_idx + 1))
                    printf 'ipv4\\nhttp1.1\\nnoproxy = "*"\\n%surl = "%s"\\nuser-agent = "%s"\\n' "$qs_cert_line" "$qs_alt" "$QS_UA" >"$dir/origin.$qs_idx" || :
                    [ "$qs_idx" -lt 2 ] || break
                done <<QS_ALT_EOF
$addresses
QS_ALT_EOF
            else
                printf 'url = "%s"\\nreferer = "https://www.bilibili.com/video/%s/"\\nuser-agent = "Mozilla/5.0"\\n' "$address" "$id" >"$dir/origin" || return 1""",
        "pcm.prepare.origin_config",
    )

    head = exact_replace(
        head,
        """    case "$source:$url" in
        哔哩哔哩:bilibili:*|抖音:douyin-aac:*) ;;
        *) return 1;;
    esac""",
        """    case "$source:$url" in
        哔哩哔哩:bilibili:*|抖音:douyin-aac:*|汽水音乐:qishui:*) ;;
        *) return 1;;
    esac""",
        "public_start.source_case",
    )

    head = exact_replace(
        head,
        """    if [ "$source" = 抖音 ] && [ "${url#douyin-aac:}" != "$url" ] && binary=$(public_pcm_binary); then
        public_start_pcm "$row" "$slot" "$url" "$duration" "$binary" ""
        return "$?"
    fi
    [ "$source" = 哔哩哔哩 ] || return 1""",
        """    if [ "$source" = 抖音 ] && [ "${url#douyin-aac:}" != "$url" ] && binary=$(public_pcm_binary); then
        public_start_pcm "$row" "$slot" "$url" "$duration" "$binary" ""
        return "$?"
    fi
    if [ "$source" = 汽水音乐 ] && [ "${url#qishui:}" != "$url" ] && binary=$(public_pcm_binary); then
        public_start_pcm "$row" "$slot" "$url" "$duration" "$binary" ""
        return "$?"
    fi
    [ "$source" = 哔哩哔哩 ] || return 1""",
        "public_start.pcm_dispatch",
    )

    if "public_dedup_append_rows()" in head or "public_catalog_merge()" in head:
        head = exact_replace(
            head,
            """            n = 0; m = 0
        }
        NF >= 6 && $6 == "full" && ($1 ~ /^bilibili:BV/ || $1 ~ /^douyin-aac:[0-9]+$/) {
            r = $1 "\\t" $2 "\\t" $3 "\\t" $4 "\\t" $5 "\\tfull\\t\"""",
            """            n = 0; m = 0
        }
        NF >= 6 && $6 == "full" && ($1 ~ /^bilibili:BV/ || $1 ~ /^douyin-aac:[0-9]+$/ || $1 ~ /^qishui:[0-9]+$/) {
            r = $1 "\\t" $2 "\\t" $3 "\\t" $4 "\\t" $5 "\\tfull\\t\"""",
            "queue.dedup_append_rows",
        )
        head = exact_replace(
            head,
            """    case "$tmp" in
        *douyin-aac:*)
            printf '%s\\n' "$tmp" | SEED="${queue_shuffle_seed:-0}" awk -F '\\t' '
                BEGIN { seed = ENVIRON["SEED"] + 0; if (seed > 0) srand(seed); n = 0 }
                NF >= 6 && $6 == "full" && ($1 ~ /^bilibili:BV/ || $1 ~ /^douyin-aac:[0-9]+$/) {""",
            """    case "$tmp" in
        *douyin-aac:*|*qishui:*)
            printf '%s\\n' "$tmp" | SEED="${queue_shuffle_seed:-0}" awk -F '\\t' '
                BEGIN { seed = ENVIRON["SEED"] + 0; if (seed > 0) srand(seed); n = 0 }
                NF >= 6 && $6 == "full" && ($1 ~ /^bilibili:BV/ || $1 ~ /^douyin-aac:[0-9]+$/ || $1 ~ /^qishui:[0-9]+$/) {""",
            "queue.catalog_merge",
        )
    else:
        head = exact_replace(
            head,
            """        next)
            if [ "$mode" != single ]; then
                if [ "$scope" = theme ] && [ -n "$selection" ]; then
                    music_theme_next "$candidate_slot" "$current_index"
                    return $?
                fi
                music_local_next "$candidate_slot" "$current_index"
                return $?
            fi
            next_index=$current_index;;""",
            """        next)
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
            next_index=$current_index;;""",
            "queue.start_next_qishui_pool",
        )

    head = exact_replace(
        head,
        """public_pinned_eof() {
    { [ "$1" = 哔哩哔哩 ] || [ "$1" = 抖音 ]; } && [ "$2" -gt 0 ] && [ "$3" -ge "$2" ] &&
        [ "$3" = "$4" ] && [ "$5" -ge 2000 ]
}""",
        """public_pinned_eof() {
    { [ "$1" = 哔哩哔哩 ] || [ "$1" = 抖音 ] || [ "$1" = 汽水音乐 ]; } && [ "$2" -gt 0 ] && [ "$3" -ge "$2" ] &&
        [ "$3" = "$4" ] && [ "$5" -ge 2000 ]
}""",
        "pcm.pinned_eof",
    )

    head = exact_replace(
        head,
        'if [ "${1:-}" = --official-music ]; then\n',
        f'{qishui_module}\n\nif [ "${{1:-}}" = --official-music ]; then\n',
        "module.qishui_inject",
    )

    head = exact_replace(
        head,
        """case "$2" in
    resume)
        public_can_set_mode && read -r slot <"$state_dir/public-slot" || error '没有正在播放的哔哩哔哩歌曲。'""",
        """case "$2" in
    resume)
        if [ -f "$qs_active" ]; then
            qishui_skip replay || error '没有正在播放的汽水歌单。'
            exit 0
        fi
        public_can_set_mode && read -r slot <"$state_dir/public-slot" || error '没有正在播放的哔哩哔哩歌曲。'""",
        "control.resume",
    )

    head = exact_replace(
        head,
        """    next|previous|replay)
        music_trace "$music_entry-next"
        if [ -f "$state_dir/public-slot" ] && [ -s "$state_dir/public-queue" ] &&""",
        """    next|previous|replay)
        music_trace "$music_entry-next"
        if [ -f "$qs_active" ]; then
            qishui_skip "$2" || error '没有正在播放的汽水歌单。'
            exit 0
        fi
        if [ -f "$state_dir/public-slot" ] && [ -s "$state_dir/public-queue" ] &&""",
        "control.skip",
    )

    head = exact_replace(
        head,
        """    stop)
        { read -r _ old_req_pid _ <"$state_dir/play-request"; } 2>/dev/null || old_req_pid=""",
        """    stop)
        if qishui_stop_active; then exit 0; fi
        rm -f "$qs_queue" "$qs_index" "$qs_active" 2>/dev/null || :
        { read -r _ old_req_pid _ <"$state_dir/play-request"; } 2>/dev/null || old_req_pid=""",
        "control.stop",
    )

    head = exact_replace(
        head,
        """        if mode=$(public_mode_word "$text"); then
            if [ "$mode" != shuffle ] || public_can_set_mode; then public_set_mode "$mode"; exit $?; fi""",
        """        if mode=$(public_mode_word "$text"); then
            if [ -f "$qs_active" ] && [ "$mode" != shuffle ]; then
                error '汽水音乐暂不支持单曲循环或播放方式切换。'
            fi
            if [ "$mode" != shuffle ] || public_can_set_mode; then public_set_mode "$mode"; exit $?; fi""",
        "control.mode_word",
    )

    head = exact_replace(
        head,
        """        if auth_msg=$(music_auth_check_prompt) && [ -n "$auth_msg" ]; then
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
            failure=$?""",
        """        if ! music_source_has_online && ! music_src_enabled src_qishui; then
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
            if music_src_enabled src_qishui && qishui_fallback "$failure"; then exit 0; fi""",
        "play.source_and_fallback",
    )

    final_text = head + tail
    write_utf8_lf(output_path, final_text)
    assert_no_bom_no_cr(output_path)

    written = read_utf8_lf(output_path)
    out_idx = written.find(payload_marker)
    if out_idx < 0 or written[out_idx:] != tail:
        raise RuntimeError("内嵌二进制载荷校验失败：输出尾段与官方原版不一致！")

    syntax_ok = False if skip_syntax else test_shell_syntax(output_path)
    out_len = output_path.stat().st_size
    tail_bytes = len(tail.encode("utf-8"))
    print(f"[OK] online_music_mcp.sh: {orig_ver} -> {new_ver} ({out_len} bytes, payload={tail_bytes} bytes intact, sh -n={syntax_ok})")
    print(f"     Output: {output_path}")


# ---------------------------------------------------------------------------
# News Patcher (news_mcp.sh)
# ---------------------------------------------------------------------------

def merge_news_channel_words(words: str) -> str:
    out = words
    if "油价" not in out:
        if "金价|" in out:
            out = out.replace("金价|", "金价|油价|", 1)
        else:
            raise RuntimeError("[Hook 失效: channel_words.oil] 通道词中未找到「金价|」锚点。")
    if "联网搜" not in out:
        if "近况).*$" in out:
            out = out.replace("近况).*$", "近况|搜索|搜一下|联网搜).*$", 1)
        else:
            raise RuntimeError("[Hook 失效: channel_words.search] 通道词中未找到「近况).*$」锚点。")
    return out


def get_embedded_gz_block(text: str, func_name: str) -> str:
    m = re.search(rf"^{func_name}\(\) \{{\n.*?\n\}}$", text, re.MULTILINE | re.DOTALL)
    if not m:
        raise RuntimeError(f"未找到内嵌二进制函数 {func_name}()，官方 news_mcp.sh 结构可能已变化。")
    return m.group(0)


def patch_news(input_path: Path, output_path: Path, module_path: Path, skip_syntax: bool) -> None:
    raw = read_utf8_lf(input_path)
    plus_module = read_utf8_lf(module_path).rstrip("\n")

    if not re.search(r"^# LX06-OFFICIAL-MCP: news$", raw, re.MULTILINE):
        raise RuntimeError(f"输入文件不是官方 news_mcp.sh（缺少 # LX06-OFFICIAL-MCP: news）: {input_path}")
    if re.search(r"^# LX06-NEWS-PLUS: 1$", raw, re.MULTILINE) or re.search(r"^run_weather_pipeline\(\)", raw, re.MULTILINE):
        raise RuntimeError("输入文件已打过网络搜索 Plus 补丁，请传入官方原版 news_mcp.sh。")

    orig_web_gz = get_embedded_gz_block(raw, "emit_web_gz")
    orig_cal_gz = get_embedded_gz_block(raw, "emit_calendar_gz")

    sha_matches = re.findall(r"helper_path mcp-web-tool ([0-9a-f]{64}) emit_web_gz", raw)
    if not sha_matches:
        raise RuntimeError("[Hook 失效: helper.web_sha256] 未能在官方 news_mcp.sh 中提取 mcp-web-tool 的 SHA256。")
    web_tool_sha = sha_matches[0]
    for s in sha_matches[1:]:
        if s != web_tool_sha:
            raise RuntimeError(f"[Hook 冲突: helper.web_sha256] 官方脚本中出现多个不同的 mcp-web-tool SHA256: {web_tool_sha} vs {s}")
    plus_module_resolved = plus_module.replace("__MCP_WEB_TOOL_SHA256__", web_tool_sha)

    text = exact_replace(raw, "# LX06-LOG-NAME: 网络搜索\n", "# LX06-LOG-NAME: 网络搜索 Plus\n", "header.log_name")
    text, orig_ver, new_ver = update_script_version_header(text, "plus")
    text = exact_replace(
        text,
        "# LX06-OFFICIAL-MCP: news\n",
        "# LX06-OFFICIAL-MCP: news\n# LX06-NEWS-PLUS: 1\n",
        "header.plus_marker",
    )

    cw_m = re.search(r"^# LX06-MCP-CHANNEL-WORDS: ([^\n]+)$", text, re.MULTILINE)
    if not cw_m:
        raise RuntimeError("[Hook 失效: header.channel_words] 未找到 # LX06-MCP-CHANNEL-WORDS: 行。")
    merged_cw = merge_news_channel_words(cw_m.group(1))
    text = text[: cw_m.start()] + f"# LX06-MCP-CHANNEL-WORDS: {merged_cw}" + text[cw_m.end() :]

    plus_fields_spec = [
        {"name": "weather_builtin_enabled", "env": "WEATHER_BUILTIN_ENABLED", "label": "开启内置天气", "type": "checkbox", "widget": "switch", "default": "true"},
        {"name": "qweather_enabled", "env": "QWEATHER_ENABLED", "label": "开启和风天气", "type": "checkbox", "widget": "switch", "default": "false"},
        {"name": "weather_priority", "env": "WEATHER_PRIORITY", "label": "天气来源优先级", "type": "select", "default": "builtin,qweather", "options": ["builtin,qweather", "qweather,builtin"], "optionLabels": ["内置天气优先（失败回退和风）", "和风天气优先（失败回退内置）"]},
        {"name": "qweather_url", "env": "QWEATHER_URL", "label": "和风天气 API 地址（推荐 7d，兼容 3d）", "type": "text", "maxBytes": 512, "placeholder": "https://your-host.re.qweatherapi.com/v7/weather/7d?key=你的Key"},
        {"name": "qweather_default_location", "env": "QWEATHER_DEFAULT_LOCATION", "label": "和风默认位置（选填，留空自动用天气默认城市）", "type": "text", "maxBytes": 64, "placeholder": "留空即可；也可填经纬度或 LocationID，如 117.199,39.0851"},
        {"name": "qweather_timeout_ms", "env": "QWEATHER_TIMEOUT_MS", "label": "和风天气超时（毫秒）", "type": "number", "min": 1000, "max": 20000, "step": 500, "format": "integer", "default": "8000", "group": "advanced"},
        {"name": "search_builtin_enabled", "env": "SEARCH_BUILTIN_ENABLED", "label": "开启内置搜索", "type": "checkbox", "widget": "switch", "default": "true"},
        {"name": "baidu_search_enabled", "env": "BAIDU_SEARCH_ENABLED", "label": "开启百度千帆搜索", "type": "checkbox", "widget": "switch", "default": "false"},
        {"name": "search_source_priority", "env": "SEARCH_PRIORITY", "label": "搜索来源优先级", "type": "select", "default": "builtin,baidu", "options": ["builtin,baidu", "baidu,builtin"], "optionLabels": ["内置搜索优先（失败回退百度千帆）", "百度千帆优先（失败回退内置）"]},
        {"name": "baidu_search_url", "env": "BAIDU_SEARCH_URL", "label": "百度千帆 API 地址", "type": "text", "maxBytes": 512, "default": "https://qianfan.baidubce.com/v2/ai_search/web_search"},
        {"name": "baidu_search_api_key", "env": "BAIDU_SEARCH_API_KEY", "label": "百度千帆 API Key（留空保存保留原值）", "type": "password", "maxBytes": 512},
        {"name": "ax5_search_max_results", "env": "AX5_SEARCH_MAX_RESULTS", "label": "百度千帆返回条数", "type": "number", "min": 1, "max": 5, "step": 1, "format": "integer", "default": "3", "group": "advanced"},
        {"name": "ax5_search_timeout_ms", "env": "AX5_SEARCH_TIMEOUT_MS", "label": "百度千帆超时（毫秒）", "type": "number", "min": 1000, "max": 20000, "step": 500, "format": "integer", "default": "8000", "group": "advanced"},
    ]
    plus_field_names = [f["name"] for f in plus_fields_spec]

    def transform_news_schema(schema: dict) -> dict:
        new_fields = []
        inserted = False
        for f in schema.get("fields", []):
            if f.get("name") == "mcp_channel_words":
                new_fields.extend(plus_fields_spec)
                f["default"] = merge_news_channel_words(str(f.get("default", "")))
                new_fields.append(f)
                inserted = True
            else:
                new_fields.append(f)
        if not inserted:
            raise RuntimeError("[Hook 失效: extension.fields] 官方配置 JSON 中未找到 mcp_channel_words 字段。")

        conditions = list(schema.get("conditions") or [])
        conditions.append({"id": "qweather-on", "source": "settings.qweather_enabled", "equals": "true"})
        conditions.append({"id": "baidu-on", "source": "settings.baidu_search_enabled", "equals": "true"})

        visibility = list(schema.get("visibility") or [])
        for t in ("fields.qweather_url", "fields.qweather_default_location", "fields.qweather_timeout_ms"):
            visibility.append({"target": t, "conditions": ["qweather-on"]})
        for t in ("fields.baidu_search_url", "fields.baidu_search_api_key", "fields.ax5_search_max_results", "fields.ax5_search_timeout_ms"):
            visibility.append({"target": t, "conditions": ["baidu-on"]})

        new_actions = []
        updated_save = False
        for act in schema.get("actions", []):
            if act.get("id") == "save":
                new_act_fields = []
                inserted_save = False
                for fn in act.get("fields", []):
                    if fn == "mcp_channel_words":
                        new_act_fields.extend(plus_field_names)
                        new_act_fields.append(fn)
                        inserted_save = True
                    else:
                        new_act_fields.append(fn)
                if not inserted_save:
                    new_act_fields.extend(plus_field_names)
                act["fields"] = new_act_fields
                updated_save = True
            new_actions.append(act)
        if not updated_save:
            raise RuntimeError("[Hook 失效: extension.actions] 未找到 save 动作。")
        new_actions.append({"id": "test-weather", "label": "测试天气", "fields": []})
        new_actions.append({"id": "test-search", "label": "测试搜索", "fields": []})

        return {
            "version": schema["version"],
            "title": "网络搜索 Plus",
            "description": "可查指定日期的天气、新闻、日历和实时行情。支持内置来源与和风天气、百度千帆，可单独开启并设置优先级，高优先级失败时自动回退下一来源。",
            "load": schema["load"],
            "fields": new_fields,
            "conditions": conditions,
            "visibility": visibility,
            "actions": new_actions,
        }

    text = update_lx06_extension_json(text, transform_news_schema)

    text = exact_replace(
        text,
        'quote() { printf \'%s\' "$1" | "$TOOL" quote; }\n',
        f'quote() {{ printf \'%s\' "$1" | "$TOOL" quote; }}\n\n{plus_module_resolved}\n',
        "module.plus_inject",
    )

    text = regex_single_replace(
        text,
        r"""    case "\$query" in\n        \*未来\*\|\*接下来\*\|\*这几天\*\|\*三天\*\|\*一周\*\|\*今天\*明天\*\) day=forecast;;\n        \*后天\*\|\*後天\*\) day=day_after;;\n        \*明天\*\|\*明日\*\) day=tomorrow;;\n        \*\) day=today;;\n    esac\n    city=\$\(printf '%s' "\$query" \| sed -E \\\n(        -e 's/\^\(\(小爱同学\|[^\n]+\)\)\+//' \\\n)?        -e 's/\^\(\(请\|麻烦\|能不能\)\?帮我\|请问\|请\|给我\|告诉我\|我想知道\)\?\(查一下\|查一查\|查查\|查\|查询\|看一下\|看看\|搜索一下\|搜索\|搜一下\|播报\|预报\)\?\(\[\[:space:\]:,\]\|，\|：\)\*//' \\\n        -e 's/\^\(今天\|今日\|明天\|明日\|后天\|後天\|现在\|当地\|本地\|我这里\|我这儿\|未来三天\|未来几天\|未来\|接下来几天\|这几天\)\+//' \\\n        -e 's/\(今天\|今日\|明天\|明日\|后天\|後天\|未来三天\|未来几天\|未来\|接下来几天\|这几天\|现在\|当地\|本地\|我这里\|我这儿\|的\)\*\(天气\.\*\|气温\.\*\|会不会下雨\.\*\|会下雨\.\*\|下不下雨\.\*\|下雨\.\*\|降雨\.\*\|会下雪\.\*\|下雪\.\*\|降雪\.\*\|要不要带伞\.\*\|需要带伞\.\*\|带不带伞\.\*\|需要打伞\.\*\|要打伞\.\*\|打伞\.\*\|带伞\.\*\|降温\.\*\|冷不冷\.\*\|热不热\.\*\|多少度\.\*\|几度\.\*\)\$//' \\\n        -e 's/\^\[\[:space:\]\]\+\|\(\[\[:space:\]\?!\]\|，\|、\|。\|！\|？\)\+\$//g'\)""",
        lambda m: (
            """    case "$query" in
        *未来*|*接下来*|*这几天*|*最近*|*近几天*|*近[0-9一二两三四五六七]天*|*三天*|*五天*|*七天*|*一周*|*今天*明天*) day=forecast;;
        *后天*|*後天*) day=day_after;;
        *明天*|*明日*) day=tomorrow;;
        *) day=today;;
    esac
    city=$(printf '%s' "$query" | sed -E \\
"""
            + (m.group(1) or "")
            + """        -e 's/^((请|麻烦|能不能)?帮我|请问|请|给我|告诉我|我想知道)?(查一下|查一查|查查|查|查询|看一下|看看|搜索一下|搜索|搜一下|播报|预报)?([[:space:]:,]|，|：)*//' \\
        -e 's/^(今天|今日|明天|明日|后天|後天|现在|当地|本地|我这里|我这儿|(未来|接下来|最近|近)([0-9]+|[一二两三四五六七八九十几]+)(天|日)|(未来|最近|接下来)(一周|几天)|未来|接下来|最近|这几天)+//' \\
        -e 's/(今天|今日|明天|明日|后天|後天|(未来|接下来|最近|近)([0-9]+|[一二两三四五六七八九十几]+)(天|日)|(未来|最近|接下来)(一周|几天)|未来|接下来|最近|这几天|现在|当地|本地|我这里|我这儿|的)*(天气.*|气温.*|会不会下雨.*|会下雨.*|下不下雨.*|下雨.*|降雨.*|会下雪.*|下雪.*|降雪.*|要不要带伞.*|需要带伞.*|带不带伞.*|需要打伞.*|要打伞.*|打伞.*|带伞.*|降温.*|冷不冷.*|热不热.*|多少度.*|几度.*)$//' \\
        -e 's/^[[:space:]]+|([[:space:]?!]|，|、|。|！|？)+$//g')
    city=$(ax5_sanitize_weather_city "$city")"""
        ),
        "weather_request.forecast_patterns",
    )

    text = regex_single_replace(
        text,
        r"""        weather\)\n            helper=\$\(helper_path mcp-web-tool [0-9a-f]{64} emit_web_gz\) \|\| return 1\n            request=\$\(weather_request "\$query"\) \|\| \{\n                \[ "\$\?" = 2 \] \|\| return 1\n                printf '%s\\n' '\{"code":1,"message":"当前预报只覆盖今天、明天和后天。"\}'\n                return 0\n            \}\n            printf '%s' "\$request" \| query_helper env DB_WEATHER_CITY="\$\{WEATHER_CITY:-北京\}" "\$helper" --weather;;""",
        lambda _m: """        weather)
            if request=$(weather_request "$query"); then
                run_weather_pipeline weather "$request" "$query" ""
            else
                if [ "$?" = 2 ]; then
                    if is_true "${QWEATHER_ENABLED:-false}" && out=$(weather_via_qweather '{}' "$query" "") && [ -n "$out" ]; then
                        printf '%s\\n' "$out"
                        return 0
                    fi
                    printf '%s\\n' '{"code":1,"message":"当前预报只覆盖今天、明天和后天（和风天气改为 /v7/weather/7d 可支持未来7天）。"}'
                    return 0
                fi
                return 1
            fi;;""",
        "search.weather_pipeline",
    )

    text = regex_single_replace(
        text,
        r"""        news\)\n            helper=\$\(helper_path mcp-web-tool [0-9a-f]{64} emit_web_gz\) \|\| return 1\n            quoted=\$\(quote "\$query"\) \|\| return 1\n            printf '\{"query":%s\}' "\$quoted" \| query_helper "\$helper" --news;;""",
        lambda _m: """        news)
            run_search_pipeline "$query" news;;""",
        "search.news_pipeline",
    )

    text = exact_replace(
        text,
        r"""                parsed=$(printf '%s' "$text" | sed -E 's/未来一周|未来七天|(下下|上|下|本|这)?(个)?(周|星期|礼拜)(一|二|三|四|五|六|日|天|末|[1-7])?|(大)?前天|大后天|昨日|昨天|昨晚|([0-9]{4}(-|年|\/))?[0-9]{1,2}(-|月|\/)[0-9]{1,2}(日|号)?//g')
                city=$(weather_request "$parsed" | "$TOOL" get city 2>/dev/null || :)
                case "$city" in 出门|外面|这里|我们这里|这边|我这边|我们这边|本地|当地|要不要|要不要出门|会|查询下|下|查询|*出门*|*需要*|*会不会*) city='';; esac""",
        r"""                parsed=$(printf '%s' "$text" | sed -E 's/(未来|最近|接下来|近)([0-9]+|[一二两三四五六七八九十几]+)(天|日)|(未来|最近|接下来)(一周|几天)|这几天|(下下|上|下|本|这)?(个)?(周|星期|礼拜)(一|二|三|四|五|六|日|天|末|[1-7])?|(大)?前天|大后天|昨日|昨天|昨晚|([0-9]{4}(-|年|\/))?[0-9]{1,2}(-|月|\/)[0-9]{1,2}(日|号)?//g')
                city=$(weather_request "$parsed" | "$TOOL" get city 2>/dev/null || :)
                city=$(ax5_sanitize_weather_city "$city")""",
        "dated_request.weather_strip",
    )

    text = regex_single_replace(
        text,
        r"""    helper=\$\(helper_path mcp-web-tool [0-9a-f]{64} emit_web_gz\) \|\| return 1\n    printf '%s' "\$raw" \| query_helper env DB_WEATHER_CITY="\$\{WEATHER_CITY:-北京\}" "\$helper" --dated "\$kind" "\$text\"""",
        lambda _m: """    case "$kind" in
        weather)
            run_weather_pipeline dated "$raw" "$text" "$city";;
        news)
            run_search_pipeline "$text" dated_news "$raw";;
        *) return 1;;
    esac""",
        "dated_request.pipeline_dispatch",
    )

    text = regex_single_replace(
        text,
        r"""        if \[ "\$ai_kind" = search \] && \[ -n "\$terms" \] && \[ "\$\(search_kind "\$query"\)" != weather \]; then\n            helper=\$\(helper_path mcp-web-tool [0-9a-f]{64} emit_web_gz\) \|\| exit 1\n            printf '\{"query":%s\}' "\$\(quote "\$terms"\)" \| query_helper "\$helper" --lookup\n            exit \$\?\n        fi""",
        lambda _m: """        if [ "$ai_kind" = search ] && [ -n "$terms" ] && [ "$(search_kind "$query")" != weather ]; then
            run_search_pipeline "$terms" lookup || printf '%s\\n' '{"code":1,"message":"暂时无法完成搜索，请稍后再试。"}'
            exit 0
        fi""",
        "mcp_tool.lookup_pipeline",
    )

    text = exact_replace(
        text,
        """        if headline_query "$query"; then
            # Already formatted by the verified news helper. Keep the complete
            # bulletin and skip a second model request for rewriting it.
            out=$(search '热点新闻') || out=''
            message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null) || message=''
            case "$message" in
                *热点简报*|*新闻简报*) ;;
                *) message='暂时没有取到今天的热点新闻，请稍后再试。';;
            esac
            printf '{"code":0,"direct":true,"message":%s}\\n' "$(quote "$message")"
            exit 0
        fi""",
        """        if headline_query "$query"; then
            out=$(run_search_pipeline '今天热点新闻' headline) || out=''
            code=$(printf '%s' "$out" | "$TOOL" get code 2>/dev/null) || code=1
            message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null) || message=''
            if [ "$code" != 0 ] || [ -z "$message" ]; then
                message='暂时没有取到今天的热点新闻，请稍后再试。'
            fi
            printf '{"code":0,"direct":true,"message":%s}\\n' "$(quote "$message")"
            exit 0
        fi""",
        "mcp_tool.headline_pipeline",
    )

    text = exact_replace(
        text,
        """    --web-action)
        case "${2:-}" in
            load)
                config=$("$SETTINGS" show "$0") || exit 1
                values=$(printf '%s' "$config" | "$TOOL" get values) || exit 1
                printf '{"message":"已读取网络搜索配置。","values":%s}\\n' "$values";;
            save) "$SETTINGS" save "$0";;
            *) exit 2;;
        esac;;""",
        """    --show-readiness)
        show_readiness;;
    --web-test-weather)
        err_file=$(mktemp /tmp/lx06-test-err.XXXXXX) || err_file=''
        if is_true "${QWEATHER_ENABLED:-false}"; then
            if out=$(AX5_ERR_FILE="$err_file" weather_via_qweather '{}' '今天天气怎么样' '') && [ -n "$out" ]; then
                rm -f "$err_file"
                message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null | "$TOOL" clip 1200) || message='成功'
                printf '{"message":%s}\\n' "$(quote "天气测试：[和风天气] ${message}")"
                exit 0
            fi
            err_detail=$(cat "$err_file" 2>/dev/null || :)
            rm -f "$err_file"
            [ -n "$err_detail" ] || err_detail='请检查和风天气配置或网络连接'
            if is_true "${WEATHER_BUILTIN_ENABLED:-true}" && weather_via_builtin dated '{}' '今天天气怎么样' >/dev/null 2>&1; then
                printf '{"message":%s}\\n' "$(quote "天气测试：和风天气失败（${err_detail}）；内置天气回退可用。")"
            else
                printf '{"message":%s}\\n' "$(quote "天气测试：和风天气失败（${err_detail}）。")"
            fi
            exit 1
        elif is_true "${WEATHER_BUILTIN_ENABLED:-true}"; then
            rm -f "$err_file"
            out=$(weather_via_builtin dated '{}' '今天天气怎么样') || out='{"code":1,"message":"内置天气查询失败，请检查网络连接。"}'
            code=$(printf '%s' "$out" | "$TOOL" get code 2>/dev/null) || code=1
            message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null | "$TOOL" clip 1200) || message='天气测试失败。'
            printf '{"message":%s}\\n' "$(quote "天气测试：[内置天气] ${message}")"
            [ "$code" = 0 ] || exit 1
        else
            rm -f "$err_file"
            printf '{"message":%s}\\n' "$(quote "天气测试：天气查询来源均已关闭，请在配置中开启至少一个来源。")"
            exit 1
        fi;;
    --web-test-search)
        err_file=$(mktemp /tmp/lx06-test-err.XXXXXX) || err_file=''
        if is_true "${BAIDU_SEARCH_ENABLED:-false}"; then
            if out=$(AX5_ERR_FILE="$err_file" search_via_baidu '今天有什么热点新闻' news) && [ -n "$out" ]; then
                rm -f "$err_file"
                message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null | "$TOOL" clip 1200) || message='成功'
                printf '{"message":%s}\\n' "$(quote "搜索测试：[百度千帆] ${message}")"
                exit 0
            fi
            err_detail=$(cat "$err_file" 2>/dev/null || :)
            rm -f "$err_file"
            [ -n "$err_detail" ] || err_detail='请检查百度千帆配置或网络连接'
            if is_true "${SEARCH_BUILTIN_ENABLED:-true}" && search_via_builtin '今天有什么热点新闻' news '{}' >/dev/null 2>&1; then
                printf '{"message":%s}\\n' "$(quote "搜索测试：百度千帆失败（${err_detail}）；内置搜索回退可用。")"
            else
                printf '{"message":%s}\\n' "$(quote "搜索测试：百度千帆失败（${err_detail}）。")"
            fi
            exit 1
        elif is_true "${SEARCH_BUILTIN_ENABLED:-true}"; then
            rm -f "$err_file"
            out=$(search_via_builtin '今天有什么热点新闻' news '{}') || out='{"code":1,"message":"内置搜索失败，请检查网络连接。"}'
            code=$(printf '%s' "$out" | "$TOOL" get code 2>/dev/null) || code=1
            message=$(printf '%s' "$out" | "$TOOL" get message 2>/dev/null | "$TOOL" clip 1200) || message='搜索测试失败。'
            printf '{"message":%s}\\n' "$(quote "搜索测试：[内置搜索] ${message}")"
            [ "$code" = 0 ] || exit 1
        else
            rm -f "$err_file"
            printf '{"message":%s}\\n' "$(quote "搜索测试：搜索来源均已关闭，请在配置中开启至少一个来源。")"
            exit 1
        fi;;
    --web-action)
        case "${2:-}" in
            load)
                config=$("$SETTINGS" show "$0") || exit 1
                values=$(printf '%s' "$config" | "$TOOL" get values) || exit 1
                if status=$("$SETTINGS" run "$0" /bin/sh "$0" --configured --show-readiness 2>/dev/null) &&
                   case "$status" in '{"message":'*'}') true;; *) false;; esac; then
                    printf '{"values":%s,%s\\n' "$values" "${status#\\{}"
                else
                    printf '{"message":"已读取网络搜索配置。","values":%s}\\n' "$values"
                fi;;
            save) "$SETTINGS" save "$0";;
            test-weather)
                exec "$SETTINGS" run "$0" /bin/sh "$0" --configured --web-test-weather;;
            test-search)
                exec "$SETTINGS" run "$0" /bin/sh "$0" --configured --web-test-search;;
            *) exit 2;;
        esac;;""",
        "cli.web_actions_and_tests",
    )

    write_utf8_lf(output_path, text)
    assert_no_bom_no_cr(output_path)

    written = read_utf8_lf(output_path)
    if get_embedded_gz_block(written, "emit_web_gz") != orig_web_gz:
        raise RuntimeError("内嵌二进制校验失败：emit_web_gz() 与官方原版不一致！")
    if get_embedded_gz_block(written, "emit_calendar_gz") != orig_cal_gz:
        raise RuntimeError("内嵌二进制校验失败：emit_calendar_gz() 与官方原版不一致！")
    if "__MCP_WEB_TOOL_SHA256__" in written:
        raise RuntimeError("占位符校验失败：输出中仍残留 __MCP_WEB_TOOL_SHA256__！")

    syntax_ok = False if skip_syntax else test_shell_syntax(output_path)
    out_len = output_path.stat().st_size
    print(f"[OK] news_mcp.sh: {orig_ver} -> {new_ver} ({out_len} bytes, web_sha256={web_tool_sha[:12]}..., binaries intact, sh -n={syntax_ok})")
    print(f"     Output: {output_path}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="LX06 Companion Script Patcher (macOS/Linux)")
    parser.add_argument("-s", "--source-dir", help="官方 12个配套脚本 目录")
    parser.add_argument("-o", "--output-dir", help="输出目录（默认 <source-dir>/patched-<ver>）")
    parser.add_argument("--only", choices=["all", "music", "news"], default="all", help="仅构建指定脚本")
    parser.add_argument("--skip-syntax-check", action="store_true", help="跳过 sh -n 语法检查")
    args = parser.parse_args(argv)

    patchers_root = Path(__file__).resolve().parent.parent
    repo_root = patchers_root.parent

    if args.source_dir:
        source_dir = Path(args.source_dir).expanduser().resolve()
    else:
        found = find_latest_official_script_dir(repo_root)
        if not found:
            raise RuntimeError("未在 releases/ 下自动找到官方 12个配套脚本 目录，请通过 -s/--source-dir 手动指定。")
        source_dir = found

    if not source_dir.is_dir():
        raise RuntimeError(f"官方脚本目录不存在: {source_dir}")

    if args.output_dir:
        output_dir = Path(args.output_dir).expanduser().resolve()
    else:
        probe = source_dir / ("news_mcp.sh" if args.only == "news" else "online_music_mcp.sh")
        ver_tag = get_script_version_tag(probe)
        output_dir = source_dir / f"patched-{ver_tag}"
    output_dir.mkdir(parents=True, exist_ok=True)

    print("=== LX06 Companion Script Patcher ===")
    print(f"Source : {source_dir}")
    print(f"Output : {output_dir}")
    print(f"Target : {args.only}")
    print("")

    if args.only in ("all", "music"):
        patch_online_music(
            source_dir / "online_music_mcp.sh",
            output_dir / "online_music_mcp.sh",
            patchers_root / "music" / "modules" / "qishui.sh",
            args.skip_syntax_check,
        )

    if args.only in ("all", "news"):
        patch_news(
            source_dir / "news_mcp.sh",
            output_dir / "news_mcp.sh",
            patchers_root / "news" / "modules" / "plus.sh",
            args.skip_syntax_check,
        )

    print("")
    print("全部补丁构建并校验完成。")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        raise SystemExit(1)
