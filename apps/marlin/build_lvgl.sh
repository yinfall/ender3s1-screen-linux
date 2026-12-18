#!/bin/bash
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-/tmp/ender3s1_lvgl_build}"
OUT_DIR="$SCRIPT_DIR/third_party/lvgl"
LVGL_VER="v9.2.2"

if [ "$OUT_DIR/liblvgl.a" -nt "$SCRIPT_DIR/lv_conf.h" ] && [ "$OUT_DIR/liblvgl.a" -nt "$0" ] && [ -f "$OUT_DIR/lvgl.h" ]; then
    echo "LVGL $LVGL_VER already built at $OUT_DIR"
    exit 0
fi

mkdir -p "$BUILD_DIR" "$OUT_DIR"
cd "$BUILD_DIR"

if [ ! -d "lvgl-$LVGL_VER" ]; then
    echo "=== Cloning LVGL $LVGL_VER (shallow) ==="
    git clone --depth 1 --branch "$LVGL_VER" https://github.com/lvgl/lvgl.git "lvgl-$LVGL_VER"
fi

LVGL_SRC="$BUILD_DIR/lvgl-$LVGL_VER"
OBJ_DIR="$BUILD_DIR/obj"
rm -rf "$OBJ_DIR"
mkdir -p "$OBJ_DIR"

echo "=== Cross-compiling LVGL $LVGL_VER for ARM926EJ-S ==="
# Collect all C sources under src/ (skipping unused assembly/GPU/OS-specific files automatically via lv_conf.h)
SRCS=$(find "$LVGL_SRC/src" -name '*.c' | sort)
CFLAGS="-O2 -DLV_CONF_INCLUDE_SIMPLE -I$SCRIPT_DIR -I$LVGL_SRC -I$LVGL_SRC/src"

printf "%s\n" $SRCS | xargs -P"$(nproc)" -I{} bash -c '
    src="$1"
    rel="${src#'"$LVGL_SRC"'/}"
    obj="'"$OBJ_DIR"'/${rel//\//_}.o"
    '"${LVGL_CC:-arm-linux-gnueabi-gcc}"' '"$CFLAGS"' -c "$src" -o "$obj"
' _ {}

"${LVGL_AR:-arm-linux-gnueabi-ar}" rcs "$OUT_DIR/liblvgl.a" "$OBJ_DIR"/*.o
cp "$LVGL_SRC/lvgl.h" "$LVGL_SRC/lv_version.h" "$OUT_DIR/"
rm -rf "$OUT_DIR/src"
mkdir -p "$OUT_DIR/src"
(cd "$LVGL_SRC/src" && find . -name '*.h' -exec cp --parents {} "$OUT_DIR/src/" \;)

ls -lh "$OUT_DIR/liblvgl.a"
