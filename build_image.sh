#!/bin/bash
set -e

# MicroSD Dual-Partition Disk Image Generator for Ender 3 S1 Screen (F1C100s)
# Builds a 96MB MBR raw image suitable for flashing with Rufus / BalenaEtcher:
# - Sector 16: U-Boot SPL + U-Boot Main (8KB offset)
# - Partition 1 (47MB, FAT32): BOOT (boot.scr, zImage, DTB)
# - Partition 2 (48MB, EXT4): ROOTFS (Persistent Read-Write Linux Root Filesystem)
# Supports both local WSL and GitHub Actions environments

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$REPO_DIR/build}"
OUTPUT_DIR="${OUTPUT_DIR:-$REPO_DIR/output}"
IMG_PATH="$OUTPUT_DIR/ender3s1_linux.img"
ROOTFS="${ROOTFS:-$BUILD_DIR/rootfs}"
TMP_DIR="/tmp/ender3s1_img_build_$$"

mkdir -p "$OUTPUT_DIR" "$TMP_DIR"
echo "=== Building Bootable Dual-Partition SD Card Image (96MB) ==="

# 0. Compile boot.scr from boot.cmd
if [ -f "$OUTPUT_DIR/boot.cmd" ]; then
    echo "[0/5] Compiling boot.scr from boot.cmd..."
    mkimage -C none -A arm -T script -d "$OUTPUT_DIR/boot.cmd" "$OUTPUT_DIR/boot.scr" >/dev/null
fi

# 1. Create 47MB FAT32 BOOT partition
echo "[1/5] Preparing Partition 1: FAT32 BOOT (47MB)..."
dd if=/dev/zero of="$TMP_DIR/part1.fat" bs=1M count=47 status=none
mkfs.vfat -F 32 -n "BOOT" "$TMP_DIR/part1.fat" >/dev/null

mcopy -i "$TMP_DIR/part1.fat" "$OUTPUT_DIR/boot.scr" ::
mcopy -i "$TMP_DIR/part1.fat" "$OUTPUT_DIR/suniv-f1c100s-licheepi-nano.dtb" ::
mcopy -i "$TMP_DIR/part1.fat" "$OUTPUT_DIR/zImage" ::

# 2. Create 48MB EXT4 ROOTFS partition populated with rootfs
echo "[2/5] Preparing Partition 2: EXT4 ROOTFS (48MB)..."
dd if=/dev/zero of="$TMP_DIR/part2.ext4" bs=1M count=48 status=none
if [ -d "$ROOTFS" ]; then
    mkfs.ext4 -F -L "ROOTFS" -d "$ROOTFS" "$TMP_DIR/part2.ext4" >/dev/null 2>&1
else
    mkfs.ext4 -F -L "ROOTFS" "$TMP_DIR/part2.ext4" >/dev/null 2>&1
fi

# 3. Create 96MB disk image with MBR partition table
echo "[3/5] Creating 96MB MBR partition table..."
dd if=/dev/zero of="$IMG_PATH" bs=1M count=96 status=none
printf "2048,96256,c,*\n98304,,83\n" | sfdisk "$IMG_PATH" >/dev/null 2>&1

# 4. Write U-Boot SPL + Main at sector 16 (8KB offset)
echo "[4/5] Writing U-Boot to sector 16 (8KB offset)..."
dd if="$OUTPUT_DIR/u-boot-sunxi-with-spl.bin" of="$IMG_PATH" bs=1k seek=8 conv=notrunc status=none

# 5. Write Partition 1 at 1MB (sector 2048) and Partition 2 at 48MB (sector 98304)
echo "[5/5] Writing Partition 1 (BOOT) and Partition 2 (ROOTFS)..."
dd if="$TMP_DIR/part1.fat" of="$IMG_PATH" bs=1M seek=1 conv=notrunc status=none
dd if="$TMP_DIR/part2.ext4" of="$IMG_PATH" bs=1M seek=48 conv=notrunc status=none

rm -rf "$TMP_DIR"
echo "=== SUCCESS: 96MB Dual-Partition Image created at $IMG_PATH ==="
ls -lh "$IMG_PATH"

# 6. Compress to ZIP for GitHub Releases & Rufus
echo "=== Compressing Image to ZIP (only ~6MB) ==="
ZIP_PATH="$OUTPUT_DIR/ender3s1_linux.img.zip"
zip -j -9 "$ZIP_PATH" "$IMG_PATH"
ls -lh "$ZIP_PATH"
