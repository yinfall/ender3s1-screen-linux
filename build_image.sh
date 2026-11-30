#!/bin/bash
set -e

# MicroSD Disk Image Generator for Ender 3 S1 Screen (F1C100s)
# Builds a standard 64MB MBR raw image suitable for flashing with Rufus / BalenaEtcher

WORK_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUTPUT_DIR="$WORK_DIR/output"
IMG_PATH="$OUTPUT_DIR/ender3s1_linux.img"
TMP_DIR="/tmp/ender3s1_img_build"

echo "=== Building Bootable SD Card Image ==="
mkdir -p "$TMP_DIR"

# 0. Compile boot.scr from boot.cmd
if [ -f "$OUTPUT_DIR/boot.cmd" ]; then
    echo "[0/4] Compiling boot.scr from boot.cmd..."
    mkimage -C none -A arm -T script -d "$OUTPUT_DIR/boot.cmd" "$OUTPUT_DIR/boot.scr" >/dev/null
fi

# 1. Create 63MB FAT32 filesystem with kernel, dtb, boot.scr
echo "[1/4] Preparing FAT32 partition..."
dd if=/dev/zero of="$TMP_DIR/part.fat" bs=1M count=63 status=none
mkfs.vfat -F 32 -n "BOOT" "$TMP_DIR/part.fat" >/dev/null

mcopy -i "$TMP_DIR/part.fat" "$OUTPUT_DIR/boot.scr" ::
mcopy -i "$TMP_DIR/part.fat" "$OUTPUT_DIR/suniv-f1c100s-licheepi-nano.dtb" ::
mcopy -i "$TMP_DIR/part.fat" "$OUTPUT_DIR/zImage" ::

# 2. Create 64MB disk image with MBR partition table
echo "[2/4] Partitioning disk image..."
dd if=/dev/zero of="$IMG_PATH" bs=1M count=64 status=none
echo '2048,,c,*' | sfdisk "$IMG_PATH" >/dev/null 2>&1

# 3. Write U-Boot SPL + Main at sector 16 (8KB offset)
echo "[3/4] Flashing U-Boot with LCD driver to sector 16 (8KB offset)..."
dd if="$OUTPUT_DIR/u-boot-sunxi-with-spl.bin" of="$IMG_PATH" bs=1k seek=8 conv=notrunc status=none

# 4. Write FAT32 partition at sector 2048 (1MB offset)
echo "[4/4] Writing partition payload..."
dd if="$TMP_DIR/part.fat" of="$IMG_PATH" bs=1M seek=1 conv=notrunc status=none

rm -rf "$TMP_DIR"
echo "=== SUCCESS: Image created at $IMG_PATH (Size: 64MB) ==="
ls -lh "$IMG_PATH"
