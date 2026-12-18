#!/bin/bash
set -e

# U-Boot Builder for Ender 3 S1 Screen (F1C100s)
# Builds U-Boot v2027.01-rc3 with Ender 3 S1 480x272 display and 4K framebuffer fix patch
# Supports both local WSL and GitHub Actions environments

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$REPO_DIR/build}"
OUTPUT_DIR="${OUTPUT_DIR:-$REPO_DIR/output}"
PATCH_FILE="$REPO_DIR/patches/0001-u-boot-f1c100s-ender3s1-screen.patch"

mkdir -p "$BUILD_DIR" "$OUTPUT_DIR"
cd "$BUILD_DIR"

echo "=== 1. Cloning U-Boot (v2027.01-rc3) ==="
if [ ! -d "u-boot" ]; then
    git clone https://source.denx.de/u-boot/u-boot.git -b v2027.01-rc3 --depth 1
fi
cd u-boot

echo "=== 2. Applying Ender 3 S1 Screen Patch ==="
if git apply --reverse --check "$PATCH_FILE" 2>/dev/null; then
    echo "Patch already applied; skipping patch step."
else
    echo "Applying patch: $PATCH_FILE"
    git apply -v "$PATCH_FILE"
    echo "Patch applied successfully."
fi

echo "=== 3. Compiling U-Boot ==="
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- licheepi_nano_defconfig
# The MCU can be transmitting while the screen reboots. Never accept console input.
scripts/config --set-val BOOTDELAY -2 -e SPL_SILENT_CONSOLE -e SILENT_CONSOLE
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- olddefconfig
make -j$(nproc) ARCH=arm CROSS_COMPILE=arm-linux-gnueabi-

echo "=== 4. Exporting U-Boot Binary ==="
cp u-boot-sunxi-with-spl.bin "$OUTPUT_DIR/u-boot-sunxi-with-spl.bin"

echo "=== SUCCESS: U-Boot binary built successfully at $OUTPUT_DIR/u-boot-sunxi-with-spl.bin ==="
ls -lh "$OUTPUT_DIR/u-boot-sunxi-with-spl.bin"
