#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC_DIR="$ROOT/runtime/cascade-standalone/src"
DOUBAO_SRC="$ROOT/runtime/doubao/src"
COMMON_SRC="$ROOT/runtime/common"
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
  "$SRC_DIR/cs_turn.c"
  "$SRC_DIR/cs_audio_mcp.c"
  "$SRC_DIR/cs_llm.c"
  "$SRC_DIR/cs_opus_dl.c"
  "$DOUBAO_SRC/json.c"
  "$DOUBAO_SRC/echo.c"
  "$DOUBAO_SRC/text_match.c"
  "$COMMON_SRC/control_asr.c"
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

LEGACY="${LX06_LEGACY_LIB:-}"
if [ -n "$LEGACY" ] && [ -f "$LEGACY/sysarm-libc-2.25.so" ]; then
  CRT="${CRT_DIR:-/usr/arm-linux-gnueabihf/lib}"
  GCC_LIB_DIR="${GCC_LIB_DIR:-$(dirname "$("$CC" -print-file-name=crtbeginS.o)")}"
  OBJ_DIR=$(mktemp -d "$OUT_DIR/.cascade-standalone-obj-XXXXXX")
  trap 'rm -rf "$OBJ_DIR"' EXIT
  OBJS=()
  idx=0
  for src in "${SOURCES[@]}"; do
    obj="$OBJ_DIR/src_${idx}.o"
    "$CC" -D_POSIX_C_SOURCE=200809L -D_TIME_BITS=32 -DXZ_JSON_MAX_TOKENS=4096 -std=c11 -O2 -fPIE \
      -Wall -Wextra -Werror -pthread -I"$SRC_DIR" -c "$src" -o "$obj"
    OBJS+=("$obj")
    idx=$((idx + 1))
  done
  "$CC" -D_POSIX_C_SOURCE=200809L -D_TIME_BITS=32 -O2 -fPIE -Wall -Wextra -Werror \
    -c "$ROOT/hooks/webd/shim225.c" -o "$OBJ_DIR/shim225.o"
  OBJS+=("$OBJ_DIR/shim225.o")
  cat > "$OBJ_DIR/stat_shim.c" <<'EOF'
extern int __xstat(int ver, const char *path, void *buf);
extern int __fxstat(int ver, int fd, void *buf);
extern int __lxstat(int ver, const char *path, void *buf);
int stat(const char *path, void *buf) { return __xstat(3, path, buf); }
int fstat(int fd, void *buf) { return __fxstat(3, fd, buf); }
int lstat(const char *path, void *buf) { return __lxstat(3, path, buf); }
EOF
  "$CC" -O2 -fPIE -Wall -Wextra -Werror -c "$OBJ_DIR/stat_shim.c" -o "$OBJ_DIR/stat_shim.o"
  OBJS+=("$OBJ_DIR/stat_shim.o")
  "$CC" -nostdlib -pie -Wl,--dynamic-linker,/lib/ld-linux-armhf.so.3 \
    -Wl,-z,relro,-z,now -Wl,--unresolved-symbols=ignore-in-shared-libs \
    "$CRT/Scrt1.o" "$CRT/crti.o" "$GCC_LIB_DIR/crtbeginS.o" \
    "${OBJS[@]}" \
    "$LEGACY/sysarm-libdl.so.2" "$LEGACY/sysarm-libpthread.so.0" \
    "$LEGACY/sysarm-libc-2.25.so" "$LEGACY/sysarm-libgcc_s.so.1" \
    -lgcc "$GCC_LIB_DIR/crtendS.o" "$CRT/crtn.o" -o "$BIN"
else
  "$CC" -D_POSIX_C_SOURCE=200809L -DXZ_JSON_MAX_TOKENS=4096 -std=c11 -O2 -fPIE -pie \
    -Wall -Wextra -Werror -pthread -I"$SRC_DIR" \
    -Wl,-z,relro,-z,now \
    "${SOURCES[@]}" -ldl -o "$BIN"
fi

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
