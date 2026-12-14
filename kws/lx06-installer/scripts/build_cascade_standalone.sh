#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC_DIR="$ROOT/runtime/cascade-standalone/src"
JSON_SRC="$ROOT/runtime/doubao/src/json.c"
TPL="$ROOT/runtime/cascade-standalone/cascade_standalone_watch.sh.tpl"
OUT_DIR="${OUT_DIR:-$ROOT/build}"
mkdir -p "$OUT_DIR"

SOURCES=(
  "$SRC_DIR/main.c"
  "$SRC_DIR/cs_tls.c"
  "$SRC_DIR/cs_vad.c"
  "$SRC_DIR/cs_text.c"
  "$SRC_DIR/cs_asr.c"
  "$SRC_DIR/cs_tts.c"
  "$SRC_DIR/cs_audio_mcp.c"
  "$SRC_DIR/cs_llm.c"
  "$JSON_SRC"
)

if [ "${1:-}" = "host" ]; then
  gcc -D_POSIX_C_SOURCE=200809L -DXZ_JSON_MAX_TOKENS=4096 -std=c11 -O2 -g \
    -Wall -Wextra -Werror -pthread -I"$SRC_DIR" \
    "${SOURCES[@]}" -ldl -o "$OUT_DIR/cascade-standalone-host"
  ls -la "$OUT_DIR/cascade-standalone-host"
  exit 0
fi

BIN="$OUT_DIR/cascade-standalone-arm"
CC="${ARM_CC:-arm-linux-gnueabihf-gcc}"
STRIP="${ARM_STRIP:-arm-linux-gnueabihf-strip}"
READELF="${ARM_READELF:-arm-linux-gnueabihf-readelf}"

"$CC" -D_POSIX_C_SOURCE=200809L -DXZ_JSON_MAX_TOKENS=4096 -std=c11 -O2 -fPIE -pie \
  -Wall -Wextra -Werror -pthread -I"$SRC_DIR" \
  -Wl,-z,relro,-z,now \
  "${SOURCES[@]}" -ldl -o "$BIN"

"$STRIP" --strip-all "$BIN"

if "$READELF" --dyn-syms -W "$BIN" | grep -Eq '@GLIBC_2\.(2[6-9]|[3-9][0-9])'; then
  echo "ERROR: unsupported glibc ABI (>2.25) in $BIN" >&2
  "$READELF" --dyn-syms -W "$BIN" | grep -E '@GLIBC_2\.(2[6-9]|[3-9][0-9])' >&2
  exit 1
fi

sha256sum "$BIN"
ls -la "$BIN"

if [ "${SKIP_PACK:-0}" != "1" ]; then
  python3 "$SCRIPT_DIR/pack_cascade_watch.py" \
    --template "$TPL" \
    --binary "$BIN" \
    --output "$OUT_DIR/cascade_standalone_watch.sh" \
    --strict-size
fi
