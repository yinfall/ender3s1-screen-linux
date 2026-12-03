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

# Create inittab (triple console: 10-Pin UART2 + LCD Screen + USB Virtual Serial)
cat << 'EOF' > etc/inittab
::sysinit:/etc/init.d/rcS
ttyS0::respawn:-/bin/sh
tty0::respawn:-/bin/sh
::respawn:/usr/bin/usbconsole
::ctrlaltdel:/sbin/reboot
::shutdown:/bin/umount -a -r
EOF

# Create init.d/rcS
cat << 'EOF' > etc/init.d/rcS
#!/bin/sh
mount -a 2>/dev/null
# Auto-enable USB Virtual Serial (CDC ACM) on boot so PC recognizes the board immediately
/usr/bin/usbmode serial >/dev/null 2>&1 || true
EOF
chmod +x etc/init.d/rcS

# Create fstab
cat << 'EOF' > etc/fstab
proc            /proc              proc     defaults          0       0
sysfs           /sys               sysfs    defaults          0       0
devtmpfs        /dev               devtmpfs defaults          0       0
tmpfs           /tmp               tmpfs    defaults          0       0
configfs        /sys/kernel/config configfs defaults          0       0
/dev/mmcblk0p1  /boot              vfat     defaults,noatime  0       0
EOF

# Create /usr/bin/autologin & /usr/bin/usbconsole for automatic USB Serial (ttyGS0) login
mkdir -p usr/bin
cat << 'EOF' > usr/bin/autologin
#!/bin/sh
exec /bin/sh -l
EOF
chmod +x usr/bin/autologin

cat << 'EOF' > usr/bin/usbconsole
#!/bin/sh
# Silently wait for /dev/ttyGS0 (e.g. while USB is in udisk/net/host/off mode)
while [ ! -c /dev/ttyGS0 ]; do
    sleep 2
done
mkdir -p /var/run
echo $$ > /var/run/usbconsole.pid
exec /sbin/getty -L -i -n -l /usr/bin/autologin 115200 ttyGS0 vt100 2>/dev/null
EOF
chmod +x usr/bin/usbconsole

# Create /usr/bin/usbmode helper for dynamic Host/Peripheral/Gadget switching
cat << 'EOF' > usr/bin/usbmode
#!/bin/sh
# USB OTG Dual-Role & ConfigFS Gadget switcher for Ender 3 S1 Screen (F1C100s)

CFGFS="/sys/kernel/config"
G="$CFGFS/usb_gadget/g1"

# If invoked from USB serial (/dev/ttyGS0) to switch USB mode, detach into a new session
# so disconnecting ttyGS0 does not kill this script halfway via SIGHUP.
CUR_TTY="$(tty 2>/dev/null || true)"
if [ "$CUR_TTY" = "/dev/ttyGS0" ] && [ -n "$1" ] && [ "$1" != "status" ] && [ -z "$USBMODE_DETACHED" ]; then
    echo "Notice: Switching USB mode from USB serial will disconnect this COM port in 1s..."
    setsid sh -c 'trap "" HUP; sleep 1; USBMODE_DETACHED=1 exec "$@"' _ "$0" "$@" </dev/null >/dev/null 2>&1 &
    exit 0
fi
trap '' HUP

find_musb_mode() {
    for f in /sys/devices/platform/soc/1c13000.usb/musb-hdrc.*/mode; do
        if [ -e "$f" ]; then
            echo "$f"
            return 0
        fi
    done
    return 1
}

find_udc() {
    ls /sys/class/udc 2>/dev/null | head -n 1
}

ensure_configfs() {
    grep -q " $CFGFS " /proc/mounts || mount -t configfs none "$CFGFS" 2>/dev/null || true
}

cleanup_gadget() {
    # Stop DHCP server if running from net/rndis mode
    if [ -f /var/run/udhcpd-usb0.pid ]; then
        kill "$(cat /var/run/udhcpd-usb0.pid 2>/dev/null)" 2>/dev/null || true
        rm -f /var/run/udhcpd-usb0.pid
    fi
    # Cleanly release /dev/ttyGS0 shell if running
    if [ -f /var/run/usbconsole.pid ]; then
        UPID="$(cat /var/run/usbconsole.pid 2>/dev/null || true)"
        if [ -n "$UPID" ] && [ "$UPID" != "$$" ] && [ "$UPID" != "$PPID" ]; then
            kill "$UPID" 2>/dev/null || true
            sleep 1
        fi
        rm -f /var/run/usbconsole.pid
    fi
    if [ -d "$G" ]; then
        echo "" > "$G/UDC" 2>/dev/null || true
        rm -f "$G"/configs/c.1/*.usb0 2>/dev/null || true
        rm -f "$G/os_desc/c.1" 2>/dev/null || true
        rmdir "$G/configs/c.1/strings/0x409" 2>/dev/null || true
        rmdir "$G/configs/c.1" 2>/dev/null || true
        for fn in "$G"/functions/*; do
            [ -d "$fn" ] && rmdir "$fn" 2>/dev/null || true
        done
        rmdir "$G/strings/0x409" 2>/dev/null || true
        rmdir "$G" 2>/dev/null || true
    fi
    # Remount /boot if it was unmounted for udisk mode
    if [ -b /dev/mmcblk0p1 ] && ! grep -q " /boot " /proc/mounts; then
        mount /dev/mmcblk0p1 /boot 2>/dev/null || true
    fi
}

setup_base_gadget() {
    VID="$1"
    PID="$2"
    PROD="$3"
    SER="$4"
    ensure_configfs
    mkdir -p "$G/strings/0x409" "$G/configs/c.1/strings/0x409"
    echo "$VID" > "$G/idVendor"
    echo "$PID" > "$G/idProduct"
    echo 0x0100 > "$G/bcdDevice"
    echo 0x0200 > "$G/bcdUSB"
    echo "Creality-Linux" > "$G/strings/0x409/manufacturer"
    echo "$PROD" > "$G/strings/0x409/product"
    echo "$SER" > "$G/strings/0x409/serialnumber"
    echo 250 > "$G/configs/c.1/MaxPower"
}

start_usb_net_ip() {
    ifconfig usb0 192.168.7.2 netmask 255.255.255.0 up 2>/dev/null || true
    # Start lightweight DHCP server (like postmarketOS, no default router pushed so PC keeps internet)
    mkdir -p /var/lib/misc /var/run
    touch /var/lib/misc/udhcpd.leases
    cat << 'DHCPEOF' > /tmp/udhcpd-usb0.conf
start           192.168.7.10
end             192.168.7.20
interface       usb0
opt subnet      255.255.255.0
opt lease       86400
pidfile         /var/run/udhcpd-usb0.pid
lease_file      /var/lib/misc/udhcpd.leases
DHCPEOF
    udhcpd /tmp/udhcpd-usb0.conf 2>/dev/null || true
}

MUSB_MODE="$(find_musb_mode || true)"
UDC_NAME="$(find_udc || true)"

case "$1" in
    status)
        echo "=== USB OTG Status ==="
        if [ -n "$MUSB_MODE" ]; then
            echo "MUSB Mode : $(cat "$MUSB_MODE") ($MUSB_MODE)"
        else
            echo "MUSB Mode : Not found (check &usbphy and MUSB driver)"
        fi
        if [ -n "$UDC_NAME" ]; then
            echo "UDC State : $(cat "/sys/class/udc/$UDC_NAME/state" 2>/dev/null) ($UDC_NAME)"
        else
            echo "UDC State : No UDC found"
        fi
        if [ -d "$G/functions" ]; then
            echo "Gadget Fn : $(ls "$G/functions" 2>/dev/null | tr '\n' ' ')"
        else
            echo "Gadget Fn : None"
        fi
        echo "Host Devs :"
        for d in /sys/bus/usb/devices/*/product; do
            [ -f "$d" ] && echo "  - $(cat "$d")"
        done
        ;;
    host)
        cleanup_gadget
        if [ -z "$MUSB_MODE" ]; then
            echo "Error: MUSB mode sysfs node not found!"
            exit 1
        fi
        echo host > "$MUSB_MODE"
        echo "Switched USB to HOST mode (plug in mouse/keyboard/U-disk with 5V power)."
        ;;
    serial)
        cleanup_gadget
        [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
        if [ -z "$UDC_NAME" ]; then
            echo "Error: No UDC device found!"
            exit 1
        fi
        setup_base_gadget 0x1d6b 0x0104 "Ender3S1 USB Serial" "E3S1-SER-01"
        echo 0x02 > "$G/bDeviceClass"
        echo "CDC ACM Serial" > "$G/configs/c.1/strings/0x409/configuration"
        mkdir -p "$G/functions/acm.usb0"
        ln -s "$G/functions/acm.usb0" "$G/configs/c.1/"
        echo "$UDC_NAME" > "$G/UDC"
        echo "USB Gadget active: Virtual Serial (CDC ACM) on /dev/ttyGS0"
        ;;
    udisk)
        BACKING="${2:-/dev/mmcblk0p1}"
        cleanup_gadget
        if [ "$BACKING" = "/dev/mmcblk0p1" ]; then
            sync
            umount /boot 2>/dev/null || umount -l /boot 2>/dev/null || true
        fi
        if [ ! -e "$BACKING" ]; then
            echo "Error: Backing storage $BACKING not found!"
            exit 1
        fi
        [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
        if [ -z "$UDC_NAME" ]; then
            echo "Error: No UDC device found!"
            exit 1
        fi
        setup_base_gadget 0x1d6b 0x0105 "Ender3S1 USB Storage" "E3S1-MSC-01"
        echo "USB Mass Storage" > "$G/configs/c.1/strings/0x409/configuration"
        mkdir -p "$G/functions/mass_storage.usb0"
        # Critical for Allwinner sunxi-musb + Windows compatibility: disable STALL and FUA
        echo 0 > "$G/functions/mass_storage.usb0/stall"
        echo 1 > "$G/functions/mass_storage.usb0/lun.0/removable"
        echo 0 > "$G/functions/mass_storage.usb0/lun.0/ro"
        echo 1 > "$G/functions/mass_storage.usb0/lun.0/nofua"
        echo "$BACKING" > "$G/functions/mass_storage.usb0/lun.0/file"
        ln -s "$G/functions/mass_storage.usb0" "$G/configs/c.1/"
        echo "$UDC_NAME" > "$G/UDC"
        echo "USB Gadget active: Mass Storage (stall=0) exposing $BACKING"
        echo "Tip: Safely eject on PC, then run 'usbmode off' to remount /boot."
        ;;
    net)
        # CDC NCM: Native plug-and-play driver on Windows 10/11 (UsbNcm.sys), Linux, and macOS
        cleanup_gadget
        [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
        if [ -z "$UDC_NAME" ]; then
            echo "Error: No UDC device found!"
            exit 1
        fi
        setup_base_gadget 0x1d6b 0x0106 "Ender3S1 USB NCM Net" "E3S1-NCM-01"
        echo 0xEF > "$G/bDeviceClass"
        echo 0x02 > "$G/bDeviceSubClass"
        echo 0x01 > "$G/bDeviceProtocol"
        echo "CDC NCM Ethernet" > "$G/configs/c.1/strings/0x409/configuration"
        mkdir -p "$G/functions/ncm.usb0"
        echo "02:e3:51:00:00:02" > "$G/functions/ncm.usb0/dev_addr"
        echo "02:e3:51:00:00:01" > "$G/functions/ncm.usb0/host_addr"
        ln -s "$G/functions/ncm.usb0" "$G/configs/c.1/"
        echo "$UDC_NAME" > "$G/UDC"
        sleep 1
        start_usb_net_ip
        echo "USB Gadget active: CDC NCM Ethernet (Board IP: 192.168.7.2/24, DHCP enabled)"
        echo "Tip: PC gets IP automatically (192.168.7.10-20) or use static 192.168.7.1; ping 192.168.7.2."
        ;;
    rndis)
        # Legacy RNDIS fallback with dedicated PID (0x0107) and Windows MSFT100 OS descriptors
        cleanup_gadget
        [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
        if [ -z "$UDC_NAME" ]; then
            echo "Error: No UDC device found!"
            exit 1
        fi
        setup_base_gadget 0x1d6b 0x0107 "Ender3S1 USB RNDIS" "E3S1-RND-01"
        echo 0xEF > "$G/bDeviceClass"
        echo 0x02 > "$G/bDeviceSubClass"
        echo 0x01 > "$G/bDeviceProtocol"
        echo 1 > "$G/os_desc/use"
        echo 0xcd > "$G/os_desc/b_vendor_code"
        echo "MSFT100" > "$G/os_desc/qw_sign"
        echo "RNDIS Network" > "$G/configs/c.1/strings/0x409/configuration"
        mkdir -p "$G/functions/rndis.usb0"
        echo "02:e3:51:00:01:02" > "$G/functions/rndis.usb0/dev_addr"
        echo "02:e3:51:00:01:01" > "$G/functions/rndis.usb0/host_addr"
        echo "RNDIS" > "$G/functions/rndis.usb0/os_desc/interface.rndis/compatible_id"
        echo "5162001" > "$G/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id"
        ln -s "$G/functions/rndis.usb0" "$G/configs/c.1/"
        ln -s "$G/configs/c.1" "$G/os_desc/"
        echo "$UDC_NAME" > "$G/UDC"
        sleep 1
        start_usb_net_ip
        echo "USB Gadget active: RNDIS Ethernet (Board IP: 192.168.7.2/24, DHCP enabled)"
        ;;
    combo)
        # Composite 2-in-1 gadgets (strictly within F1C100s 4KB OTG SRAM D: <= 4 IN / 2 OUT EPs)
        SUB="${2:-udisk}"
        case "$SUB" in
            udisk|disk|serial+udisk)
                BACKING="${3:-/dev/mmcblk0p1}"
                cleanup_gadget
                if [ "$BACKING" = "/dev/mmcblk0p1" ]; then
                    sync
                    umount /boot 2>/dev/null || umount -l /boot 2>/dev/null || true
                fi
                if [ ! -e "$BACKING" ]; then
                    echo "Error: Backing storage $BACKING not found!"
                    exit 1
                fi
                [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
                if [ -z "$UDC_NAME" ]; then
                    echo "Error: No UDC device found!"
                    exit 1
                fi
                setup_base_gadget 0x1d6b 0x0108 "Ender3S1 Serial+Disk" "E3S1-CMB-SD"
                echo 0xEF > "$G/bDeviceClass"
                echo 0x02 > "$G/bDeviceSubClass"
                echo 0x01 > "$G/bDeviceProtocol"
                echo "Serial + Mass Storage" > "$G/configs/c.1/strings/0x409/configuration"
                mkdir -p "$G/functions/acm.usb0" "$G/functions/mass_storage.usb0"
                echo 0 > "$G/functions/mass_storage.usb0/stall"
                echo 1 > "$G/functions/mass_storage.usb0/lun.0/removable"
                echo 0 > "$G/functions/mass_storage.usb0/lun.0/ro"
                echo 1 > "$G/functions/mass_storage.usb0/lun.0/nofua"
                echo "$BACKING" > "$G/functions/mass_storage.usb0/lun.0/file"
                ln -s "$G/functions/acm.usb0" "$G/configs/c.1/"
                ln -s "$G/functions/mass_storage.usb0" "$G/configs/c.1/"
                echo "$UDC_NAME" > "$G/UDC"
                echo "USB Combo active: Virtual Serial (/dev/ttyGS0) + Mass Storage ($BACKING)"
                ;;
            net|serial+net)
                cleanup_gadget
                [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
                if [ -z "$UDC_NAME" ]; then
                    echo "Error: No UDC device found!"
                    exit 1
                fi
                setup_base_gadget 0x1d6b 0x0109 "Ender3S1 Serial+Net" "E3S1-CMB-SN"
                echo 0xEF > "$G/bDeviceClass"
                echo 0x02 > "$G/bDeviceSubClass"
                echo 0x01 > "$G/bDeviceProtocol"
                echo "Serial + CDC NCM Net" > "$G/configs/c.1/strings/0x409/configuration"
                mkdir -p "$G/functions/ncm.usb0" "$G/functions/acm.usb0"
                echo "02:e3:51:00:02:02" > "$G/functions/ncm.usb0/dev_addr"
                echo "02:e3:51:00:02:01" > "$G/functions/ncm.usb0/host_addr"
                ln -s "$G/functions/ncm.usb0" "$G/configs/c.1/"
                ln -s "$G/functions/acm.usb0" "$G/configs/c.1/"
                echo "$UDC_NAME" > "$G/UDC"
                sleep 1
                start_usb_net_ip
                echo "USB Combo active: Virtual Serial (/dev/ttyGS0) + CDC NCM Net (192.168.7.2, DHCP)"
                ;;
            netdisk|net+udisk)
                BACKING="${3:-/dev/mmcblk0p1}"
                cleanup_gadget
                if [ "$BACKING" = "/dev/mmcblk0p1" ]; then
                    sync
                    umount /boot 2>/dev/null || umount -l /boot 2>/dev/null || true
                fi
                if [ ! -e "$BACKING" ]; then
                    echo "Error: Backing storage $BACKING not found!"
                    exit 1
                fi
                [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
                if [ -z "$UDC_NAME" ]; then
                    echo "Error: No UDC device found!"
                    exit 1
                fi
                setup_base_gadget 0x1d6b 0x010a "Ender3S1 Net+Disk" "E3S1-CMB-ND"
                echo 0xEF > "$G/bDeviceClass"
                echo 0x02 > "$G/bDeviceSubClass"
                echo 0x01 > "$G/bDeviceProtocol"
                echo "CDC NCM + Mass Storage" > "$G/configs/c.1/strings/0x409/configuration"
                mkdir -p "$G/functions/ncm.usb0" "$G/functions/mass_storage.usb0"
                echo "02:e3:51:00:03:02" > "$G/functions/ncm.usb0/dev_addr"
                echo "02:e3:51:00:03:01" > "$G/functions/ncm.usb0/host_addr"
                echo 0 > "$G/functions/mass_storage.usb0/stall"
                echo 1 > "$G/functions/mass_storage.usb0/lun.0/removable"
                echo 0 > "$G/functions/mass_storage.usb0/lun.0/ro"
                echo 1 > "$G/functions/mass_storage.usb0/lun.0/nofua"
                echo "$BACKING" > "$G/functions/mass_storage.usb0/lun.0/file"
                ln -s "$G/functions/ncm.usb0" "$G/configs/c.1/"
                ln -s "$G/functions/mass_storage.usb0" "$G/configs/c.1/"
                echo "$UDC_NAME" > "$G/UDC"
                sleep 1
                start_usb_net_ip
                echo "USB Combo active: CDC NCM Net (192.168.7.2, DHCP) + Mass Storage ($BACKING)"
                ;;
            *)
                echo "Usage: usbmode combo {udisk [dev]|net|netdisk [dev]}"
                exit 1
                ;;
        esac
        ;;
    off)
        cleanup_gadget
        echo "USB Gadget stopped."
        ;;
    *)
        echo "Usage: usbmode {status|host|serial|udisk [dev]|net|rndis|combo [udisk|net|netdisk]|off}"
        exit 1
        ;;
esac
EOF
chmod +x usr/bin/usbmode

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
