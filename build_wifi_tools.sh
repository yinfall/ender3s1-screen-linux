#!/bin/bash
set -eu

# Build ultra-compact static ARM926EJ-S wpa_supplicant + wpa_cli (nl80211 + wext, internal TLS)
# Uses OpenWrt libnl-tiny + wpa_supplicant 2.10 with zero OpenSSL/glibc-shared dependencies.

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$REPO_DIR/build}"
CROSS_COMPILE="${CROSS_COMPILE:-arm-linux-gnueabi-}"
CC="${CROSS_COMPILE}gcc"
AR="${CROSS_COMPILE}ar"
STRIP="${CROSS_COMPILE}strip"

OUT_DIR="$BUILD_DIR/wifi-tools"
mkdir -p "$BUILD_DIR" "$OUT_DIR"

if [ -x "$OUT_DIR/wpa_supplicant" ] && [ -x "$OUT_DIR/wpa_cli" ] && [ "${FORCE_REBUILD_WIFI:-0}" != "1" ]; then
    echo "=== WiFi tools already built in $OUT_DIR (set FORCE_REBUILD_WIFI=1 to rebuild) ==="
    ls -lh "$OUT_DIR/wpa_supplicant" "$OUT_DIR/wpa_cli"
    exit 0
fi

cd "$BUILD_DIR"

echo "=== 1. Fetching libnl-tiny ==="
LIBNL_DIR="$BUILD_DIR/libnl-tiny"
if [ ! -d "$LIBNL_DIR" ]; then
    wget -c -O libnl-tiny.tar.gz "https://github.com/openwrt/libnl-tiny/archive/refs/heads/master.tar.gz"
    mkdir -p "$LIBNL_DIR"
    tar -xf libnl-tiny.tar.gz --strip-components=1 -C "$LIBNL_DIR"
fi

echo "=== 2. Compiling static libnl-tiny.a ==="
(
    cd "$LIBNL_DIR"
    rm -f *.o libnl-tiny.a
    for f in nl.c handlers.c msg.c attr.c cache.c cache_mngt.c object.c socket.c error.c genl.c genl_family.c genl_ctrl.c genl_mngt.c unl.c; do
        [ -f "$f" ] || continue
        "$CC" -Os -march=armv5te -mtune=arm926ej-s -Iinclude -D_GNU_SOURCE -c "$f" -o "${f%.c}.o"
    done
    "$AR" rcs libnl-tiny.a *.o
)

echo "=== 3. Fetching wpa_supplicant 2.10 ==="
WPA_TAR="wpa_supplicant-2.10.tar.gz"
if [ ! -f "$WPA_TAR" ]; then
    wget -c "https://w1.fi/releases/$WPA_TAR"
fi
if [ ! -d "wpa_supplicant-2.10" ]; then
    tar -xf "$WPA_TAR"
fi

echo "=== 4. Compiling compact static wpa_supplicant & wpa_cli ==="
cd "$BUILD_DIR/wpa_supplicant-2.10/wpa_supplicant"
make clean >/dev/null 2>&1 || true

cat << EOF > .config
CONFIG_DRIVER_NL80211=y
CONFIG_LIBNL_TINY=y
CONFIG_DRIVER_WEXT=y
CONFIG_CTRL_IFACE=y
CONFIG_CTRL_IFACE_UNIX=y
CONFIG_BACKEND=file
CONFIG_TLS=internal
CONFIG_INTERNAL_LIBTOMMATH=y
CONFIG_NO_STDOUT_DEBUG=y
CONFIG_NO_ROAMING=y
CONFIG_NO_VLAN=y
CONFIG_NO_RADIUS=y
CONFIG_NO_ACCOUNTING=y
CONFIG_NO_CONFIG_BLOBS=y
CONFIG_NO_RANDOM_POOL=y
CONFIG_IEEE80211N=y
CFLAGS += -Os -D_GNU_SOURCE -march=armv5te -mtune=arm926ej-s -ffunction-sections -fdata-sections -I$LIBNL_DIR/include
LDFLAGS += -static -Wl,--gc-sections -L$LIBNL_DIR
LIBS += -lnl-tiny -lm
LIBS_c += -static -Wl,--gc-sections
EOF

make -j"$(nproc)" CC="$CC" wpa_supplicant wpa_cli

"$STRIP" -s wpa_supplicant wpa_cli
cp wpa_supplicant wpa_cli "$OUT_DIR/"
echo "=== SUCCESS: Built static ARM WiFi tools ==="
ls -lh "$OUT_DIR/wpa_supplicant" "$OUT_DIR/wpa_cli"
file "$OUT_DIR/wpa_supplicant" "$OUT_DIR/wpa_cli"
