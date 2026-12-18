#!/bin/bash
set -e

# Linux 6.6 LTS Kernel Builder for Ender 3 S1 Screen (F1C100s)
# Builds zImage with built-in Busybox initramfs, UART2 storage, and LCD SimpleFB
# Supports both local WSL and GitHub Actions environments

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$REPO_DIR/build}"
OUTPUT_DIR="${OUTPUT_DIR:-$REPO_DIR/output}"
DTS_SRC="${DTS_SRC:-$REPO_DIR/suniv-f1c100s-licheepi-nano.dts}"
ROOTFS_CPIO="${ROOTFS_CPIO:-$BUILD_DIR/rootfs.cpio.gz}"

mkdir -p "$BUILD_DIR" "$OUTPUT_DIR"
cd "$BUILD_DIR"

echo "=== 1. Downloading Linux 6.6 LTS Kernel ==="
KERNEL_TAR="linux-6.6.75.tar.xz"
if [ ! -f "$KERNEL_TAR" ]; then
    wget -c "https://cdn.kernel.org/pub/linux/kernel/v6.x/$KERNEL_TAR"
fi

echo "=== 2. Extracting Linux Kernel ==="
if [ ! -d "linux-6.6.75" ]; then
    tar -xf "$KERNEL_TAR"
fi
cd linux-6.6.75

echo "=== 2.5. Applying Kernel Patches (MUSB RX FIFO + Host/Speed + RTL8192CU Fixes) ==="
for PFILE in \
    "$REPO_DIR/patches/0002-linux-musb-fix-rx-fifo-flush-regression.patch" \
    "$REPO_DIR/patches/0003-linux-musb-sunxi-host-mode-and-speed.patch" \
    "$REPO_DIR/patches/0004-linux-rtl8192cu-default-swenc.patch" \
    "$REPO_DIR/patches/0005-linux-rtl8192cu-f1c100s-rx-tune.patch"; do
    if [ -f "$PFILE" ]; then
        if patch -p1 --dry-run -R -s < "$PFILE" >/dev/null 2>&1; then
            echo "Patch $(basename "$PFILE") already applied; skipping."
        else
            patch -p1 < "$PFILE"
            echo "Applied $(basename "$PFILE") cleanly."
        fi
    fi
done

echo "=== 3. Configuring Kernel (sunxi_defconfig base) ==="
make ARCH=arm sunxi_defconfig

# Size optimizations: compile for ARMv5TEJ (ARM926EJ-S) only, optimize for size (-Os)
sed -i 's/CONFIG_ARCH_MULTI_V7=y/# CONFIG_ARCH_MULTI_V7 is not set/' .config
sed -i 's/CONFIG_CC_OPTIMIZE_FOR_PERFORMANCE=y/# CONFIG_CC_OPTIMIZE_FOR_PERFORMANCE is not set/' .config
sed -i 's/CONFIG_USB_MUSB_HOST=y/# CONFIG_USB_MUSB_HOST is not set/' .config
sed -i 's/CONFIG_USB_MUSB_GADGET=y/# CONFIG_USB_MUSB_GADGET is not set/' .config
# Reclaim ~2-3 MB RAM on 32MB DDR by disabling unused sunxi desktop/server subsystems
for sym in CONFIG_ATA CONFIG_NFS_FS CONFIG_ROOT_NFS CONFIG_SUNRPC CONFIG_SOUND CONFIG_DRM CONFIG_BT CONFIG_CAN CONFIG_MEDIA_SUPPORT CONFIG_STAGING; do
    sed -i "s/^${sym}=[ym]/# ${sym} is not set/" .config
done
echo 'CONFIG_CC_OPTIMIZE_FOR_SIZE=y' >> .config

# Ensure Allwinner SUNIV & Core peripherals are enabled
cat << EOF >> .config
CONFIG_MACH_SUNIV=y

# Dedicated storage link on UART2
CONFIG_SERIAL_8250=y
CONFIG_SERIAL_8250_CONSOLE=y
CONFIG_SERIAL_8250_NR_UARTS=4
CONFIG_SERIAL_8250_RUNTIME_UARTS=4
CONFIG_SERIAL_8250_DW=y
CONFIG_SERIAL_OF_PLATFORM=y
# CONFIG_DEBUG_LL is not set
CONFIG_UNIX=y

# Display & SimpleFB
CONFIG_FB=y
CONFIG_FB_SIMPLE=y
CONFIG_FRAMEBUFFER_CONSOLE=y
CONFIG_LOGO=y
CONFIG_FONT_8x16=y

# USB OTG Dual-Role (Host + Peripheral/Gadget via ConfigFS)
CONFIG_USB_SUPPORT=y
CONFIG_USB=y
CONFIG_PHY_SUN4I_USB=y
CONFIG_USB_MUSB_HDRC=y
CONFIG_USB_MUSB_SUNXI=y
# CONFIG_USB_MUSB_HOST is not set
# CONFIG_USB_MUSB_GADGET is not set
CONFIG_USB_MUSB_DUAL_ROLE=y
CONFIG_USB_HID=y
CONFIG_USB_STORAGE=y
CONFIG_USB_ACM=y
CONFIG_USB_SERIAL=y
CONFIG_USB_SERIAL_CH341=y
CONFIG_USB_GADGET=y
CONFIG_CONFIGFS_FS=y
CONFIG_USB_CONFIGFS=y
CONFIG_USB_CONFIGFS_SERIAL=y
CONFIG_USB_CONFIGFS_ACM=y
CONFIG_USB_CONFIGFS_MASS_STORAGE=y
CONFIG_USB_CONFIGFS_NCM=y
CONFIG_USB_CONFIGFS_RNDIS=y
CONFIG_USB_CONFIGFS_ECM=y

# Wireless LAN: Realtek RTL8188CUS USB WiFi (0bda:8176) via proven rtl8192cu driver
# Disable default WiFi power-save (CFG80211_DEFAULT_PS) for low latency and stable throughput
CONFIG_NET=y
CONFIG_PACKET=y
CONFIG_WIRELESS=y
CONFIG_WEXT_CORE=y
CONFIG_WEXT_PROC=y
CONFIG_CFG80211=y
# CONFIG_CFG80211_DEFAULT_PS is not set
CONFIG_CFG80211_WEXT=y
CONFIG_MAC80211=y
CONFIG_WLAN=y
CONFIG_WLAN_VENDOR_REALTEK=y
CONFIG_RTL_CARDS=y
CONFIG_RTLWIFI=y
CONFIG_RTLWIFI_USB=y
CONFIG_RTL8192C_COMMON=y
CONFIG_RTL8192CU=y
# CONFIG_RTLWIFI_DEBUG is not set
# CONFIG_RTL8XXXU is not set
CONFIG_CRYPTO_AES=y
CONFIG_CRYPTO_CCM=y
CONFIG_CRYPTO_GCM=y
CONFIG_CRYPTO_CMAC=y
CONFIG_CRYPTO_ARC4=y
CONFIG_CRYPTO_LIB_ARC4=y
CONFIG_CRYPTO_MICHAEL_MIC=y
CONFIG_CRYPTO_SHA1=y
CONFIG_CRYPTO_SHA256=y
CONFIG_FW_LOADER=y

# Keep unused desktop subsystems disabled
# CONFIG_ATA is not set
# CONFIG_NFS_FS is not set
# CONFIG_SUNRPC is not set
# CONFIG_SOUND is not set
# CONFIG_DRM is not set
# CONFIG_BT is not set
# CONFIG_CAN is not set
# CONFIG_MEDIA_SUPPORT is not set
# CONFIG_STAGING is not set

# Filesystem support
CONFIG_EXT4_FS=y
CONFIG_VFAT_FS=y
CONFIG_NLS_CODEPAGE_437=y
CONFIG_NLS_ISO8859_1=y
CONFIG_NLS_UTF8=y

# Built-in Initramfs (BusyBox rootfs)
CONFIG_BLK_DEV_INITRD=y
CONFIG_INITRAMFS_SOURCE="$ROOTFS_CPIO"
CONFIG_INITRAMFS_COMPRESSION_GZIP=y
EOF

make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- olddefconfig

echo "=== 4. Updating Device Tree ==="
cp "$DTS_SRC" arch/arm/boot/dts/allwinner/suniv-f1c100s-licheepi-nano.dts

echo "=== 5. Compiling Kernel and DTBs ==="
# Force re-linking initramfs if rootfs was modified
rm -f usr/initramfs_data.cpio* usr/built-in.a
make -j$(nproc) ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- zImage dtbs

echo "=== 6. Exporting Output Artifacts ==="
cp arch/arm/boot/zImage "$OUTPUT_DIR/zImage"
cp arch/arm/boot/dts/allwinner/suniv-f1c100s-licheepi-nano.dtb "$OUTPUT_DIR/suniv-f1c100s-licheepi-nano.dtb"

echo "=== SUCCESS: Linux kernel and DTB successfully built! ==="
ls -lh "$OUTPUT_DIR/zImage" "$OUTPUT_DIR/suniv-f1c100s-licheepi-nano.dtb"
