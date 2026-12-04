#!/bin/bash
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-/tmp/ender3s1_libjpeg_build}"
OUT_DIR="$SCRIPT_DIR/third_party/libjpeg"

if [ -f "$OUT_DIR/libjpeg.a" ] && [ -f "$OUT_DIR/jpeglib.h" ]; then
    echo "libjpeg already built at $OUT_DIR"
    exit 0
fi

mkdir -p "$BUILD_DIR" "$OUT_DIR"
cd "$BUILD_DIR"

if [ ! -f "jpegsrc.v9f.tar.gz" ]; then
    wget -q -O jpegsrc.v9f.tar.gz https://www.ijg.org/files/jpegsrc.v9f.tar.gz
fi
if [ ! -d "jpeg-9f" ]; then
    tar -xzf jpegsrc.v9f.tar.gz
fi
cd jpeg-9f

# Force jmemname backing-store manager targeting /mnt/cache/ (mmcblk0p2 Ext4)
# so giant Progressive JPEGs (e.g. 3840x3840) never OOM on 32MB DDR!
sed -i 's|"/usr/tmp/"|"/mnt/cache/"|g' jmemname.c
sed -i 's|"/tmp/"|"/mnt/cache/"|g' jmemname.c

./configure \
    --host=arm-linux-gnueabi \
    --disable-shared \
    --enable-static \
    --enable-maxmem=3 \
    CC=arm-linux-gnueabi-gcc \
    CFLAGS="-O2 -include unistd.h"

sed -i 's/jmemansi/jmemname/g' Makefile
make clean >/dev/null 2>&1 || true
make -j"$(nproc)" libjpeg.la

cp .libs/libjpeg.a "$OUT_DIR/"
cp jpeglib.h jconfig.h jmorecfg.h jerror.h "$OUT_DIR/"
ls -lh "$OUT_DIR/libjpeg.a"
