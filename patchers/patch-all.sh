#!/bin/sh
# Unified macOS/Linux entrypoint to patch official LX06 online_music_mcp.sh and news_mcp.sh.
#
# Examples:
#   ./patchers/patch-all.sh
#   ./patchers/patch-all.sh -s "/path/to/12个配套脚本"
#   ./patchers/patch-all.sh -s "/path/to/12个配套脚本" -o "/path/to/output" --only music
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if ! command -v python3 >/dev/null 2>&1; then
    printf 'ERROR: 未找到 python3，请先安装 Python 3。\n' >&2
    exit 1
fi

exec python3 "$SCRIPT_DIR/lib/patcher_cli.py" "$@"
