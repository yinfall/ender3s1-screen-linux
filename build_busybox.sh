#!/bin/bash
set -e

# BusyBox Rootfs Builder for Ender 3 S1 Screen (F1C100s)
# Supports both local WSL and GitHub Actions environments

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$REPO_DIR/build}"
ROOTFS="$BUILD_DIR/rootfs"
mkdir -p "$BUILD_DIR" "$ROOTFS"
cd "$BUILD_DIR"

echo "=== 1. Downloading BusyBox ==="
if [ ! -f "busybox-1.36.1.tar.bz2" ]; then
    wget -c https://busybox.net/downloads/busybox-1.36.1.tar.bz2
fi

echo "=== 2. Extracting BusyBox ==="
if [ ! -d "busybox-1.36.1" ]; then
    tar -xjf busybox-1.36.1.tar.bz2
fi
cd busybox-1.36.1

echo "=== 3. Configuring BusyBox (Static Build) ==="
make defconfig
sed -i 's/# CONFIG_STATIC is not set/CONFIG_STATIC=y/' .config
sed -i 's/CONFIG_TC=y/# CONFIG_TC is not set/' .config
sed -i 's/CONFIG_FEATURE_TC_INGRESS=y/# CONFIG_FEATURE_TC_INGRESS is not set/' .config

echo "=== 4. Compiling BusyBox ==="
make -j$(nproc) ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- install CONFIG_PREFIX="$ROOTFS"

echo "=== 5. Creating Root Filesystem Skeleton ==="
cd "$ROOTFS"
mkdir -p dev proc sys etc etc/init.d root mnt tmp var var/log var/run dev/pts

# Create init script
cat << 'EOF' > init
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t tmpfs tmpfs /tmp
mkdir -p /dev/pts
mount -t devpts devpts /dev/pts

echo ""
echo "=========================================================="
echo "    Welcome to Linux on Creality Ender 3 S1 Screen!       "
echo "    SoC: Allwinner F1C100s ARM926EJ-S 408MHz              "
echo "    DRAM: 32MB DDR1 SIP                                    "
echo "    Display: 480x272 16-bit Parallel RGB LCD               "
echo "    Console: UART2 (PE7/PE8) 115200 8N1                    "
echo "=========================================================="
echo ""

exec /sbin/init
EOF
chmod +x init

# Create inittab
cat << 'EOF' > etc/inittab
::sysinit:/etc/init.d/rcS
ttyS0::respawn:-/bin/sh
tty0::respawn:-/bin/sh
::ctrlaltdel:/sbin/reboot
::shutdown:/bin/umount -a -r
EOF

# Create init.d/rcS
cat << 'EOF' > etc/init.d/rcS
#!/bin/sh
mount -a 2>/dev/null
EOF
chmod +x etc/init.d/rcS

# Create fstab
cat << 'EOF' > etc/fstab
proc            /proc        proc     defaults          0       0
sysfs           /sys         sysfs    defaults          0       0
devtmpfs        /dev         devtmpfs defaults          0       0
tmpfs           /tmp         tmpfs    defaults          0       0
/dev/mmcblk0p1  /boot        vfat     defaults,noatime  0       0
EOF

# Static device nodes fallback
cd "$ROOTFS/dev"
SUDO_CMD=""
if [ "$(id -u)" -ne 0 ]; then
    SUDO_CMD="sudo"
fi
[ -e console ] || $SUDO_CMD mknod -m 600 console c 5 1
[ -e null ] || $SUDO_CMD mknod -m 666 null c 1 3
[ -e tty ] || $SUDO_CMD mknod -m 666 tty c 5 0
[ -e ttyS0 ] || $SUDO_CMD mknod -m 666 ttyS0 c 4 64
[ -e tty0 ] || $SUDO_CMD mknod -m 666 tty0 c 4 0
[ -e tty1 ] || $SUDO_CMD mknod -m 666 tty1 c 4 1

# Package CPIO archive
cd "$ROOTFS"
$SUDO_CMD chown -R 0:0 .
find . | cpio -o -H newc | gzip -9 > "$BUILD_DIR/rootfs.cpio.gz"
$SUDO_CMD chown -R $(id -un):$(id -gn) . "$BUILD_DIR/rootfs.cpio.gz" 2>/dev/null || true

echo "=== SUCCESS: Rootfs generated at $BUILD_DIR/rootfs.cpio.gz ==="
ls -lh "$BUILD_DIR/rootfs.cpio.gz"
