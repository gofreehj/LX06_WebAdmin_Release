#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC="$ROOT_DIR/runtime/cascade-bridge/cascade_bridge_client.c"
TPL="$ROOT_DIR/runtime/cascade-bridge/cascade_watch.sh.tpl"
OUT_DIR="$ROOT_DIR/build"
BIN_OUT="$OUT_DIR/cascade-bridge-arm"
SH_OUT="$OUT_DIR/cascade_watch.sh"

mkdir -p "$OUT_DIR"

if ! command -v arm-linux-gnueabihf-gcc >/dev/null 2>&1; then
  echo "ERROR: arm-linux-gnueabihf-gcc not found" >&2
  exit 1
fi

LEGACY="${LX06_LEGACY_LIB:-}"
if [ -n "$LEGACY" ] && [ -f "$LEGACY/sysarm-libc-2.25.so" ]; then
  echo "[1/2] Cross-compiling cascade-bridge-arm against target glibc 2.25 ($LEGACY)..."
  CRT="${CRT_DIR:-/usr/arm-linux-gnueabihf/lib}"
  GCC_LIB_DIR="${GCC_LIB_DIR:-$(dirname "$(arm-linux-gnueabihf-gcc -print-file-name=crtbeginS.o)")}"
  OBJ_DIR=$(mktemp -d "$OUT_DIR/.cascade-obj-XXXXXX")
  trap 'rm -rf "$OBJ_DIR"' EXIT
  arm-linux-gnueabihf-gcc -D_POSIX_C_SOURCE=200809L -D_TIME_BITS=32 -O2 -fPIE -Wall -Wextra -Werror -std=gnu99 \
    -c "$SRC" -o "$OBJ_DIR/client.o"
  arm-linux-gnueabihf-gcc -D_POSIX_C_SOURCE=200809L -D_TIME_BITS=32 -O2 -fPIE -Wall -Wextra -Werror \
    -c "$ROOT_DIR/hooks/webd/shim225.c" -o "$OBJ_DIR/shim225.o"
  cat > "$OBJ_DIR/stat_shim.c" <<'EOF'
extern int __xstat(int ver, const char *path, void *buf);
extern int __fxstat(int ver, int fd, void *buf);
extern int __lxstat(int ver, const char *path, void *buf);
int stat(const char *path, void *buf) { return __xstat(3, path, buf); }
int fstat(int fd, void *buf) { return __fxstat(3, fd, buf); }
int lstat(const char *path, void *buf) { return __lxstat(3, path, buf); }
EOF
  arm-linux-gnueabihf-gcc -O2 -fPIE -Wall -Wextra -Werror -c "$OBJ_DIR/stat_shim.c" -o "$OBJ_DIR/stat_shim.o"
  arm-linux-gnueabihf-gcc -nostdlib -pie -Wl,--dynamic-linker,/lib/ld-linux-armhf.so.3 \
    -Wl,-z,relro,-z,now -Wl,--unresolved-symbols=ignore-in-shared-libs \
    "$CRT/Scrt1.o" "$CRT/crti.o" "$GCC_LIB_DIR/crtbeginS.o" \
    "$OBJ_DIR/client.o" "$OBJ_DIR/shim225.o" "$OBJ_DIR/stat_shim.o" \
    "$LEGACY/sysarm-libpthread.so.0" "$LEGACY/sysarm-libc-2.25.so" "$LEGACY/sysarm-libgcc_s.so.1" \
    -lgcc "$GCC_LIB_DIR/crtendS.o" "$CRT/crtn.o" -o "$BIN_OUT"
  arm-linux-gnueabihf-strip "$BIN_OUT"
  if arm-linux-gnueabihf-readelf --dyn-syms -W "$BIN_OUT" | grep -Eq '@GLIBC_2\.(2[6-9]|[3-9][0-9])'; then
    echo "ERROR: unsupported glibc ABI (>2.25) detected" >&2
    exit 1
  fi
else
  echo "[1/2] Cross-compiling static cascade-bridge-arm (LX06_LEGACY_LIB unset)..."
  arm-linux-gnueabihf-gcc -O2 -Wall -Wextra -Werror -std=gnu99 -static -s -o "$BIN_OUT" "$SRC" -lpthread
fi

echo "[2/2] Packing WebAdmin rc105 plugin cascade_watch.sh..."
PACK_ARGS=(
  --template "$TPL"
  --binary "$BIN_OUT"
  --output "$SH_OUT"
)
if [ "${CASCADE_ALLOW_OVERSIZE:-0}" != "1" ]; then
  PACK_ARGS+=(--strict-size)
fi
python3 "$ROOT_DIR/scripts/pack_cascade_watch.py" "${PACK_ARGS[@]}"

if command -v sh >/dev/null 2>&1; then
  sh -n "$SH_OUT"
  echo "Shell syntax check passed: $SH_OUT"
fi
