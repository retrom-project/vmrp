#!/usr/bin/env bash
set -euo pipefail

export SOURCE_DATE_EPOCH=0
export ZERO_AR_DATE=1
export TZ=UTC
export LC_ALL=C

SOURCE_DIR=/source
BUILD_DIR="$SOURCE_DIR/.retrom-build"
UNICORN_DIR="$BUILD_DIR/unicorn.js/unicorn"
UNICORN_BUILD="$BUILD_DIR/unicorn-arm-build"
WEB_OUT="$BUILD_DIR/web"

# Minimal pkg-config stub so qemu/configure succeeds inside the unprivileged emsdk image without apt/root.
STUB_BIN="$BUILD_DIR/bin"
mkdir -p "$STUB_BIN" "$WEB_OUT"
cat > "$STUB_BIN/pkg-config" <<'EOF'
#!/usr/bin/env sh
case "$1" in
  --version) echo "0.29.2"; exit 0 ;;
  *) exit 1 ;;
esac
EOF
chmod +x "$STUB_BIN/pkg-config"
export PATH="$STUB_BIN:$PATH"

PATCH_MARKER="$BUILD_DIR/.unicorn-patched-commit"
BUILT_MARKER="$UNICORN_BUILD/.unicorn-built-marker"
if [ ! -f "$UNICORN_BUILD/libunicorn.a" ] || ! cmp -s "$PATCH_MARKER" "$BUILT_MARKER"; then
  rm -rf "$UNICORN_BUILD"
  emcmake cmake \
    -B "$UNICORN_BUILD" \
    -S "$UNICORN_DIR" \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF \
    -DUNICORN_ARCH=arm \
    -DUNICORN_BUILD_TESTS=OFF \
    -DUNICORN_INSTALL=OFF \
    -DUNICORN_FUZZ=OFF \
    -DUNICORN_LEGACY_STATIC_ARCHIVE=ON \
    -DCMAKE_C_FLAGS="-ffile-prefix-map=$SOURCE_DIR=/src -ffile-prefix-map=$BUILD_DIR=/build"
  emmake cmake --build "$UNICORN_BUILD" --target unicorn_archive -j"$(nproc)"
  cp "$PATCH_MARKER" "$BUILT_MARKER"
fi

EXPORTED_FUNCTIONS='["_malloc","_free","_retrom_set_heap_kb","_retrom_init","_retrom_shutdown","_retrom_event","_retrom_timer_fire","_retrom_width","_retrom_height","_retrom_pixels","_retrom_frame_seq","_retrom_set_edit_text","_retrom_get_exit_requested","_retrom_get_fatal_error"]'
EXPORTED_RUNTIME_METHODS='["FS","stringToUTF8","lengthBytesUTF8","UTF8ToString"]'

emcc -O3 -Wall -Werror=implicit-function-declaration \
  -DVMRP -DRETROM_WEB_HOST \
  -ffile-prefix-map="$SOURCE_DIR=/src" \
  -ffile-prefix-map="$BUILD_DIR=/build" \
  -I"$UNICORN_DIR/include" \
  "$SOURCE_DIR/platform/retrom/retrom_host.c" \
  "$SOURCE_DIR/platform/retrom/retrom_accel.c" \
  "$SOURCE_DIR/fileLib.c" \
  "$SOURCE_DIR/vmrp.c" \
  "$SOURCE_DIR/utils.c" \
  "$SOURCE_DIR/rbtree.c" \
  "$SOURCE_DIR/bridge.c" \
  "$SOURCE_DIR/memory.c" \
  "$UNICORN_BUILD/libunicorn.a" \
  -s MODULARIZE=1 \
  -s EXPORT_ES6=1 \
  -s EXPORT_NAME=createVmrpModule \
  -s ENVIRONMENT=web,worker \
  -s WASM=1 \
  -s ALLOW_MEMORY_GROWTH=1 \
  -s ALLOW_TABLE_GROWTH=1 \
  -s FORCE_FILESYSTEM=1 \
  -s INCOMING_MODULE_JS_API='["locateFile","wasmBinary","print","printErr","retromHost","noInitialRun"]' \
  -s EXPORTED_FUNCTIONS="$EXPORTED_FUNCTIONS" \
  -s EXPORTED_RUNTIME_METHODS="$EXPORTED_RUNTIME_METHODS" \
  -o "$WEB_OUT/vmrp.mjs"
