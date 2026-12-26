#!/bin/bash
set -e

# BusyBox Rootfs Builder for Ender 3 S1 Screen (F1C100s)
# Supports both local WSL and GitHub Actions environments

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$REPO_DIR/build}"
ROOTFS="$BUILD_DIR/marlin-rootfs"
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
mkdir -p dev proc sys etc etc/init.d root mnt boot tmp var var/log var/run dev/pts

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
echo "    Marlin: UART2 (PE7/PE8) 500000 8N1                    "
echo "=========================================================="
echo ""

exec /sbin/init
EOF
chmod +x init

# Create inittab (USB Virtual Serial console; LCD reserved for Marlin)
cat << 'EOF' > etc/inittab
::sysinit:/etc/init.d/rcS
::respawn:/usr/bin/usbconsole
::respawn:/usr/bin/start-marlin
::ctrlaltdel:/sbin/reboot
::shutdown:/bin/umount -a -r
EOF

# Create init.d/rcS
cat << 'EOF' > etc/init.d/rcS
#!/bin/sh
mount -a 2>/dev/null
# Tune VM watermarks for 32MB DDR (prevents Linux 6.6 4MB watermark_boost premature OOM!)
echo 0 > /proc/sys/vm/watermark_boost_factor 2>/dev/null || true
echo 512 > /proc/sys/vm/min_free_kbytes 2>/dev/null || true
echo 10 > /proc/sys/vm/dirty_ratio 2>/dev/null || true
echo 5 > /proc/sys/vm/dirty_background_ratio 2>/dev/null || true
# Never serve an empty RAM directory when ext4 mounting fails.
mkdir -p /mnt/cache
for i in 1 2 3 4 5; do
    [ -b /dev/mmcblk0p2 ] && break
    sleep 1
done
if mount -t ext4 -o noatime /dev/mmcblk0p2 /mnt/cache; then
    mkdir -p /mnt/cache/GCODE /mnt/cache/FIRMWARE
fi
ifconfig lo 127.0.0.1 up 2>/dev/null || true
/usr/bin/wifimgr import-boot >/dev/null 2>&1 || true
/usr/bin/usbmode boot >/dev/null 2>&1 &
/usr/bin/wifimgr daemon >/dev/null 2>&1 &
# Do not block print startup or the WiFi watchdog while waiting for internet.
(
    while :; do
        if grep -q '^state=CONNECTED$' /tmp/wifi.state 2>/dev/null; then
            if timeout 45 ntpd -n -q -p pool.ntp.org -p time.cloudflare.com; then
                sleep 21600
                continue
            fi
        fi
        sleep 60
    done
) >/dev/null 2>&1 &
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
# Wait for the USB debug device (3s interval saves forks when in USB Host/WiFi mode).
while [ ! -c /dev/ttyGS0 ]; do
    sleep 3
done
mkdir -p /var/run
echo $$ > /var/run/usbconsole.pid
exec /sbin/getty -L -i -n -l /usr/bin/autologin 115200 ttyGS0 vt100 2>/dev/null
EOF
chmod +x usr/bin/usbconsole

cat << 'EOF' > usr/bin/usbmode
#!/bin/sh
# Single-mode USB OTG Dual-Role & ConfigFS Gadget switcher for Ender-3 S1 Screen (F1C100s)
# Supported single modes: serial | net | rndis | udisk [boot|raw|dev] | host | off | status | boot

CFGFS="/sys/kernel/config"
G="$CFGFS/usb_gadget/g1"
MODE_CFG="/mnt/cache/usbmode.cfg"
HOST_SPD_CFG="/mnt/cache/usb_host_speed.cfg"
DEV_SPD_CFG="/mnt/cache/usb_dev_speed.cfg"
STATE_FILE="/tmp/usbmode.cur"
HOST_FS_SYS="/sys/module/musb_hdrc/parameters/host_fullspeed"
DEV_FS_SYS="/sys/module/musb_hdrc/parameters/device_fullspeed"

# If invoked from USB serial (/dev/ttyGS0), detach so disconnecting ttyGS0 won't SIGHUP us.
CUR_TTY="$(tty 2>/dev/null || true)"
if [ "$CUR_TTY" = "/dev/ttyGS0" ] && [ -z "$USBMODE_DETACHED" ]; then
    case "$1" in
        host|serial|udisk|net|rndis|off|dev-speed)
            echo "Switching USB mode ($1); ttyGS0 will disconnect in 1s..."
            setsid sh -c 'trap "" HUP; sleep 1; USBMODE_DETACHED=1 exec "$@"' _ "$0" "$@" </dev/null >/dev/null 2>&1 &
            exit 0
            ;;
    esac
fi
trap '' HUP

find_musb_mode() {
    for f in /sys/devices/platform/soc/1c13000.usb/musb-hdrc.*/mode; do
        [ -e "$f" ] && { echo "$f"; return 0; }
    done
    return 1
}

find_udc() {
    for i in 1 2 3 4 5; do
        u="$(ls /sys/class/udc 2>/dev/null | head -n 1)"
        [ -n "$u" ] && { echo "$u"; return 0; }
        sleep 1
    done
    return 1
}

ensure_configfs() {
    grep -q " $CFGFS " /proc/mounts || mount -t configfs none "$CFGFS" 2>/dev/null || true
}

save_mode() {
    echo "$1" > "$STATE_FILE" 2>/dev/null || true
    # Persist safe modes across reboot (never auto-boot into raw SD card export)
    case "$1" in
        serial|net|rndis|host|off)
            grep -q ' /mnt/cache ext4 ' /proc/mounts && echo "$1" > "$MODE_CFG" 2>/dev/null || true
            ;;
    esac
}

cleanup_gadget() {
    if [ -f /var/run/udhcpd-usb0.pid ]; then
        kill "$(cat /var/run/udhcpd-usb0.pid 2>/dev/null)" 2>/dev/null || true
        rm -f /var/run/udhcpd-usb0.pid
    fi
    if [ -f /var/run/telnetd-usb0.pid ]; then
        kill "$(cat /var/run/telnetd-usb0.pid 2>/dev/null)" 2>/dev/null || true
        rm -f /var/run/telnetd-usb0.pid
    fi
    if [ -f /var/run/usbconsole.pid ]; then
        UPID="$(cat /var/run/usbconsole.pid 2>/dev/null || true)"
        if [ -n "$UPID" ] && [ "$UPID" != "$$" ] && [ "$UPID" != "$PPID" ]; then
            kill "$UPID" 2>/dev/null || true
            sleep 1
        fi
        rm -f /var/run/usbconsole.pid
    fi
    ifconfig usb0 down 2>/dev/null || true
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
    # Remount /boot and /mnt/cache if unmounted during udisk mode
    if [ -b /dev/mmcblk0p1 ] && ! grep -q ' /boot ' /proc/mounts; then
        mkdir -p /boot
        mount -t vfat -o noatime /dev/mmcblk0p1 /boot 2>/dev/null || true
    fi
    if [ -b /dev/mmcblk0p2 ] && ! grep -q ' /mnt/cache ' /proc/mounts; then
        mkdir -p /mnt/cache
        mount -t ext4 -o noatime /dev/mmcblk0p2 /mnt/cache 2>/dev/null || true
    fi
    if grep -q ' /mnt/usb ' /proc/mounts; then
        umount /mnt/usb 2>/dev/null || umount -l /mnt/usb 2>/dev/null || true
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
    if command -v telnetd >/dev/null 2>&1; then
        telnetd -b 192.168.7.2 -p 23 -l /usr/bin/autologin -F >/dev/null 2>&1 &
        echo $! > /var/run/telnetd-usb0.pid
    fi
}

apply_usb_speeds() {
    # Defaults: Host = 12m (FS, rock-solid for WiFi), Device = 480m (HS, fast NCM/Udisk)
    hspd="12m"
    [ -f "$HOST_SPD_CFG" ] && hspd="$(cat "$HOST_SPD_CFG" 2>/dev/null | tr -d '\r\n')"
    if [ -w "$HOST_FS_SYS" ]; then
        if [ "$hspd" = "480m" ] || [ "$hspd" = "hs" ]; then
            echo 0 > "$HOST_FS_SYS" 2>/dev/null || true
        else
            echo 1 > "$HOST_FS_SYS" 2>/dev/null || true
        fi
    fi

    dspd="480m"
    [ -f "$DEV_SPD_CFG" ] && dspd="$(cat "$DEV_SPD_CFG" 2>/dev/null | tr -d '\r\n')"
    if [ -w "$DEV_FS_SYS" ]; then
        if [ "$dspd" = "12m" ] || [ "$dspd" = "fs" ]; then
            echo 1 > "$DEV_FS_SYS" 2>/dev/null || true
        else
            echo 0 > "$DEV_FS_SYS" 2>/dev/null || true
        fi
    fi
}

MUSB_MODE="$(find_musb_mode || true)"

case "$1" in
    boot)
        apply_usb_speeds
        TARGET="net"
        if [ -f "$MODE_CFG" ]; then
            SAVED="$(cat "$MODE_CFG" 2>/dev/null | tr -d '\r\n')"
            case "$SAVED" in
                serial|net|rndis|host|off) TARGET="$SAVED" ;;
            esac
        fi
        exec "$0" "$TARGET"
        ;;
    status)
        echo "=== USB OTG Status ==="
        echo "Mode      : $(cat "$STATE_FILE" 2>/dev/null || echo unknown)"
        [ -n "$MUSB_MODE" ] && echo "MUSB Mode : $(cat "$MUSB_MODE")"
        [ -r "$HOST_FS_SYS" ] && echo "Host Spd  : $([ "$(cat "$HOST_FS_SYS")" = "N" ] && echo '480M (HS)' || echo '12M (FS)')"
        [ -r "$DEV_FS_SYS" ] && echo "Dev Spd   : $([ "$(cat "$DEV_FS_SYS")" = "Y" ] && echo '12M (FS)' || echo '480M (HS)')"
        UDC_NAME="$(ls /sys/class/udc 2>/dev/null | head -n 1)"
        [ -n "$UDC_NAME" ] && echo "UDC State : $(cat "/sys/class/udc/$UDC_NAME/state" 2>/dev/null) ($UDC_NAME)"
        [ -d "$G/functions" ] && echo "Gadget Fn : $(ls "$G/functions" 2>/dev/null | tr '\n' ' ')"
        echo "Host Devs :"
        for d in /sys/bus/usb/devices/*; do
            [ -f "$d/idVendor" ] || continue
            vid="$(cat "$d/idVendor" 2>/dev/null)"
            pid="$(cat "$d/idProduct" 2>/dev/null)"
            [ "$vid" = "1d6b" ] && continue
            prod="$(cat "$d/product" 2>/dev/null || echo USB Device)"
            echo "  - $vid:$pid $prod"
        done
        ;;
    host-speed)
        SPD="${2:-12m}"
        case "$SPD" in
            480m|480M|hs|HS|0) VAL="480m"; FS="0" ;;
            *)                 VAL="12m";  FS="1" ;;
        esac
        if grep -q ' /mnt/cache ext4 ' /proc/mounts; then
            echo "$VAL" > "$HOST_SPD_CFG" 2>/dev/null || true
            sync
        fi
        [ -w "$HOST_FS_SYS" ] && echo "$FS" > "$HOST_FS_SYS" 2>/dev/null || true
        CUR="$(cat "$STATE_FILE" 2>/dev/null || true)"
        if [ "$CUR" = "host" ] && [ -n "$MUSB_MODE" ]; then
            echo peripheral > "$MUSB_MODE" 2>/dev/null || true
            sleep 1
            echo host > "$MUSB_MODE" 2>/dev/null || true
        fi
        echo "USB Host speed: $VAL"
        ;;
    dev-speed)
        SPD="${2:-480m}"
        case "$SPD" in
            12m|12M|fs|FS|1) VAL="12m";  FS="1" ;;
            *)               VAL="480m"; FS="0" ;;
        esac
        if grep -q ' /mnt/cache ext4 ' /proc/mounts; then
            echo "$VAL" > "$DEV_SPD_CFG" 2>/dev/null || true
            sync
        fi
        [ -w "$DEV_FS_SYS" ] && echo "$FS" > "$DEV_FS_SYS" 2>/dev/null || true
        CUR="$(cat "$STATE_FILE" 2>/dev/null || true)"
        case "$CUR" in
            net|serial|rndis) exec "$0" "$CUR" ;;
            udisk-boot)       exec "$0" udisk boot ;;
            udisk-raw)        exec "$0" udisk raw ;;
        esac
        echo "USB Device speed: $VAL"
        ;;
    host)
        cleanup_gadget
        apply_usb_speeds
        [ -n "$MUSB_MODE" ] || { echo "Error: MUSB mode sysfs node not found"; exit 1; }
        echo host > "$MUSB_MODE"
        save_mode host
        echo "USB mode: HOST"
        ;;
    serial)
        cleanup_gadget
        apply_usb_speeds
        [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
        UDC_NAME="$(find_udc || true)"
        [ -n "$UDC_NAME" ] || { echo "Error: No UDC found"; exit 1; }
        setup_base_gadget 0x1d6b 0x0104 "Marlin Screen Serial" "E3S1-SER-01"
        echo 0x02 > "$G/bDeviceClass"
        echo "CDC ACM Serial" > "$G/configs/c.1/strings/0x409/configuration"
        mkdir -p "$G/functions/acm.usb0"
        ln -s "$G/functions/acm.usb0" "$G/configs/c.1/"
        echo "$UDC_NAME" > "$G/UDC"
        save_mode serial
        echo "USB mode: SERIAL (/dev/ttyGS0)"
        ;;
    net)
        # Composite CDC NCM Network + CDC ACM Serial (PID 0x0109, Win10/11 native UsbNcm.sys + ttyGS0)
        cleanup_gadget
        apply_usb_speeds
        [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
        UDC_NAME="$(find_udc || true)"
        [ -n "$UDC_NAME" ] || { echo "Error: No UDC found"; exit 1; }
        setup_base_gadget 0x1d6b 0x0109 "Marlin Screen Net+Ser" "E3S1-CMB-SN"
        echo 0xEF > "$G/bDeviceClass"
        echo 0x02 > "$G/bDeviceSubClass"
        echo 0x01 > "$G/bDeviceProtocol"
        echo "CDC NCM Net + Serial" > "$G/configs/c.1/strings/0x409/configuration"
        mkdir -p "$G/functions/ncm.usb0" "$G/functions/acm.usb0"
        echo "02:e3:51:00:02:02" > "$G/functions/ncm.usb0/dev_addr"
        echo "02:e3:51:00:02:01" > "$G/functions/ncm.usb0/host_addr"
        ln -s "$G/functions/ncm.usb0" "$G/configs/c.1/"
        ln -s "$G/functions/acm.usb0" "$G/configs/c.1/"
        echo "$UDC_NAME" > "$G/UDC"
        sleep 1
        start_usb_net_ip
        save_mode net
        echo "USB mode: NET + SERIAL (CDC NCM 192.168.7.2/24 + /dev/ttyGS0)"
        ;;
    rndis)
        # Composite RNDIS + Serial fallback
        cleanup_gadget
        apply_usb_speeds
        [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
        UDC_NAME="$(find_udc || true)"
        [ -n "$UDC_NAME" ] || { echo "Error: No UDC found"; exit 1; }
        setup_base_gadget 0x1d6b 0x0107 "Marlin Screen RNDIS+Ser" "E3S1-RND-01"
        echo 0xEF > "$G/bDeviceClass"
        echo 0x02 > "$G/bDeviceSubClass"
        echo 0x01 > "$G/bDeviceProtocol"
        echo 1 > "$G/os_desc/use"
        echo 0xcd > "$G/os_desc/b_vendor_code"
        echo "MSFT100" > "$G/os_desc/qw_sign"
        echo "RNDIS Net + Serial" > "$G/configs/c.1/strings/0x409/configuration"
        mkdir -p "$G/functions/rndis.usb0" "$G/functions/acm.usb0"
        echo "02:e3:51:00:01:02" > "$G/functions/rndis.usb0/dev_addr"
        echo "02:e3:51:00:01:01" > "$G/functions/rndis.usb0/host_addr"
        echo "RNDIS" > "$G/functions/rndis.usb0/os_desc/interface.rndis/compatible_id"
        echo "5162001" > "$G/functions/rndis.usb0/os_desc/interface.rndis/sub_compatible_id"
        ln -s "$G/functions/rndis.usb0" "$G/configs/c.1/"
        ln -s "$G/functions/acm.usb0" "$G/configs/c.1/"
        ln -s "$G/configs/c.1" "$G/os_desc/"
        echo "$UDC_NAME" > "$G/UDC"
        sleep 1
        start_usb_net_ip
        save_mode rndis
        echo "USB mode: RNDIS + SERIAL (192.168.7.2/24 + /dev/ttyGS0)"
        ;;
    udisk)
        # Composite Mass Storage + CDC ACM Serial (PID 0x0108, keeps /dev/ttyGS0 available)
        case "$2" in
            ""|boot|p1) BACKING="/dev/mmcblk0p1"; LABEL="udisk-boot" ;;
            raw|full|sd) BACKING="/dev/mmcblk0"; LABEL="udisk-raw" ;;
            *) BACKING="$2"; LABEL="udisk" ;;
        esac
        cleanup_gadget
        apply_usb_speeds
        sync
        if [ "$BACKING" = "/dev/mmcblk0p1" ] || [ "$BACKING" = "/dev/mmcblk0" ]; then
            umount /boot 2>/dev/null || umount -l /boot 2>/dev/null || true
        fi
        if [ "$BACKING" = "/dev/mmcblk0" ] || [ "$BACKING" = "/dev/mmcblk0p2" ]; then
            umount /mnt/cache 2>/dev/null || umount -l /mnt/cache 2>/dev/null || true
        fi
        [ -e "$BACKING" ] || { echo "Error: Backing $BACKING not found"; exit 1; }
        [ -n "$MUSB_MODE" ] && echo peripheral > "$MUSB_MODE"
        UDC_NAME="$(find_udc || true)"
        [ -n "$UDC_NAME" ] || { echo "Error: No UDC found"; exit 1; }
        setup_base_gadget 0x1d6b 0x0108 "Marlin Screen Disk+Ser" "E3S1-CMB-SD"
        echo 0xEF > "$G/bDeviceClass"
        echo 0x02 > "$G/bDeviceSubClass"
        echo 0x01 > "$G/bDeviceProtocol"
        echo "Mass Storage + Serial" > "$G/configs/c.1/strings/0x409/configuration"
        mkdir -p "$G/functions/acm.usb0" "$G/functions/mass_storage.usb0"
        # Critical for Allwinner sunxi-musb + Windows compatibility
        echo 0 > "$G/functions/mass_storage.usb0/stall"
        echo 1 > "$G/functions/mass_storage.usb0/lun.0/removable"
        echo 0 > "$G/functions/mass_storage.usb0/lun.0/ro"
        echo 1 > "$G/functions/mass_storage.usb0/lun.0/nofua"
        echo "$BACKING" > "$G/functions/mass_storage.usb0/lun.0/file"
        ln -s "$G/functions/acm.usb0" "$G/configs/c.1/"
        ln -s "$G/functions/mass_storage.usb0" "$G/configs/c.1/"
        echo "$UDC_NAME" > "$G/UDC"
        save_mode "$LABEL"
        echo "USB mode: MASS STORAGE + SERIAL ($BACKING + /dev/ttyGS0)"
        ;;
    mount-usb)
        mkdir -p /mnt/usb
        if grep -q ' /mnt/usb ' /proc/mounts; then
            DEV="$(awk '$2=="/mnt/usb"{print $1}' /proc/mounts | head -n 1)"
            [ -b "$DEV" ] && exit 0
            umount -l /mnt/usb 2>/dev/null || true
        fi
        for dev in /dev/sda1 /dev/sda2 /dev/sda /dev/sdb1 /dev/sdb; do
            [ -b "$dev" ] || continue
            mount -o ro,noatime "$dev" /mnt/usb 2>/dev/null && exit 0
            mount -t vfat -o ro,noatime,shortname=mixed "$dev" /mnt/usb 2>/dev/null && exit 0
        done
        exit 1
        ;;
    off)
        cleanup_gadget
        save_mode off
        echo "USB mode: OFF"
        ;;
    *)
        echo "Usage: usbmode {status|boot|serial|net|rndis|udisk [boot|raw]|host|host-speed [12m|480m]|dev-speed [12m|480m]|off}"
        exit 1
        ;;
esac
EOF
cat << 'EOF' > usr/bin/start-marlin
#!/bin/sh
sleep 1
grep -q ' /mnt/cache ext4 ' /proc/mounts || exit 1
exec /usr/bin/virtual-storage /dev/ttyS0 /mnt/cache/GCODE /usr/bin/marlin-ui
EOF

mkdir -p usr/share/udhcpc usr/sbin lib/firmware/rtlwifi
cat << 'EOF' > usr/share/udhcpc/default.script
#!/bin/sh
[ -n "$1" ] || exit 1
case "$1" in
    deconfig)
        ifconfig "$interface" 0.0.0.0 up 2>/dev/null || true
        rm -f /tmp/wifi.ip
        ;;
    bound|renew)
        [ -n "$broadcast" ] && BROADCAST="broadcast $broadcast"
        [ -n "$subnet" ] && NETMASK="netmask $subnet"
        ifconfig "$interface" "$ip" $BROADCAST $NETMASK up 2>/dev/null || true
        if [ -n "$router" ]; then
            while route del default gw 0.0.0.0 dev "$interface" 2>/dev/null; do :; done
            for r in $router; do
                route add default gw "$r" dev "$interface" 2>/dev/null && break
            done
        fi
        if [ -n "$dns" ]; then
            : > /etc/resolv.conf
            for d in $dns; do
                echo "nameserver $d" >> /etc/resolv.conf
            done
        fi
        echo "$ip" > /tmp/wifi.ip
        if command -v telnetd >/dev/null 2>&1 && [ ! -f /var/run/telnetd-wifi.pid ]; then
            telnetd -p 23 -l /usr/bin/autologin -F >/dev/null 2>&1 &
            echo $! > /var/run/telnetd-wifi.pid
        fi
        ;;
esac
exit 0
EOF

cat << 'EOF' > usr/bin/wifimgr
#!/bin/sh
# USB WiFi (RTL8188CUS / rtl8192cu) hotplug & connection manager for Ender-3 S1 Screen
CONF="/mnt/cache/wifi.conf"
BOOT_CONF="/boot/wifi.txt"
STATE_FILE="/tmp/wifi.state"
WPA_CONF="/tmp/wpa_supplicant.conf"
WPA_PID="/var/run/wpa_supplicant.pid"
DHCP_PID="/var/run/udhcpc-wlan.pid"

find_wlan() {
    for d in /sys/class/net/*; do
        [ -d "$d/wireless" ] || [ -e "$d/phy80211" ] || continue
        basename "$d"
        return 0
    done
    return 1
}

read_cfg_val() {
    key="$1"
    file="$2"
    [ -f "$file" ] || return 0
    sed -n "s/^${key}=//p" "$file" | head -n 1 | tr -d '\r\n'
}

escape_wpa() {
    printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'
}

get_iface_ip() {
    ifconfig "$1" 2>/dev/null | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p' | head -n 1
}

get_iface_rssi() {
    awk -v dev="${1}:" '$1==dev {gsub(/\./, "", $4); print $4}' /proc/net/wireless 2>/dev/null | head -n 1
}

write_state() {
    tmp="${STATE_FILE}.tmp"
    cat << STEOF > "$tmp"
iface=$1
state=$2
ssid=$3
saved_ssid=$4
ip=$5
rssi=$6
STEOF
    mv -f "$tmp" "$STATE_FILE"
}

stop_wifi_daemons() {
    if [ -f "$DHCP_PID" ]; then
        kill "$(cat "$DHCP_PID" 2>/dev/null)" 2>/dev/null || true
        rm -f "$DHCP_PID"
    fi
    if [ -f "$WPA_PID" ]; then
        kill "$(cat "$WPA_PID" 2>/dev/null)" 2>/dev/null || true
        rm -f "$WPA_PID"
    fi
    rm -rf /var/run/wpa_supplicant /tmp/wifi.ip
}

gen_wpa_conf() {
    ssid="$1"
    psk="$2"
    cat << WEOF > "$WPA_CONF"
ctrl_interface=/var/run/wpa_supplicant
ap_scan=1
WEOF
    if [ -n "$ssid" ]; then
        es="$(escape_wpa "$ssid")"
        if [ -n "$psk" ]; then
            ep="$(escape_wpa "$psk")"
            cat << WEOF >> "$WPA_CONF"
network={
    ssid="$es"
    psk="$ep"
    key_mgmt=WPA-PSK
    scan_ssid=1
}
WEOF
        else
            cat << WEOF >> "$WPA_CONF"
network={
    ssid="$es"
    key_mgmt=NONE
    scan_ssid=1
}
WEOF
        fi
    fi
}

case "$1" in
    import-boot)
        if [ -f "$BOOT_CONF" ] && grep -q ' /mnt/cache ext4 ' /proc/mounts; then
            bssid="$(read_cfg_val SSID "$BOOT_CONF")"
            bpsk="$(read_cfg_val PSK "$BOOT_CONF")"
            if [ -n "$bssid" ]; then
                printf 'SSID=%s\nPSK=%s\n' "$bssid" "$bpsk" > "${CONF}.tmp"
                mv -f "${CONF}.tmp" "$CONF"
                sync
            fi
        fi
        ;;
    set)
        ssid="$2"
        psk="$3"
        if grep -q ' /mnt/cache ext4 ' /proc/mounts; then
            printf 'SSID=%s\nPSK=%s\n' "$ssid" "$psk" > "${CONF}.tmp"
            mv -f "${CONF}.tmp" "$CONF"
            sync
        fi
        touch /tmp/wifi.reload
        echo "WiFi config saved (SSID=$ssid)"
        ;;
    reconnect)
        touch /tmp/wifi.reload
        ;;
    status)
        [ -f "$STATE_FILE" ] && cat "$STATE_FILE" || echo "state=NO_DEVICE"
        ;;
    daemon)
        mkdir -p /var/run
        CUR_IF=""
        LAST_SIG=""
        DHCP_TICKS=0
        GW_TICKS=0
        GW_FAILS=0
        while true; do
            SAVED_SSID="$(read_cfg_val SSID "$CONF")"
            SAVED_PSK="$(read_cfg_val PSK "$CONF")"
            IFACE="$(find_wlan || true)"

            if [ -f /tmp/wifi.reload ]; then
                rm -f /tmp/wifi.reload
                stop_wifi_daemons
                [ -n "$IFACE" ] && { ifconfig "$IFACE" down 2>/dev/null || true; sleep 1; }
                CUR_IF=""
                LAST_SIG=""
                DHCP_TICKS=0
                GW_TICKS=0
                GW_FAILS=0
            fi

            if [ -z "$IFACE" ]; then
                if [ -n "$CUR_IF" ]; then
                    stop_wifi_daemons
                    CUR_IF=""
                fi
                DHCP_TICKS=0
                GW_TICKS=0
                GW_FAILS=0
                SIG="NO_DEVICE|$SAVED_SSID"
                if [ "$SIG" != "$LAST_SIG" ]; then
                    write_state "" "NO_DEVICE" "" "$SAVED_SSID" "" ""
                    LAST_SIG="$SIG"
                fi
                sleep 4
                continue
            fi

            if [ "$IFACE" != "$CUR_IF" ]; then
                stop_wifi_daemons
                CUR_IF="$IFACE"
                LAST_SIG=""
                DHCP_TICKS=0
                GW_TICKS=0
                GW_FAILS=0
                ifconfig "$IFACE" up 2>/dev/null || true
            fi

            # Always keep wpa_supplicant running on wlan0 (even with no SSID, enables Web UI WiFi scan)
            WPA_ALIVE=0
            if [ -f "$WPA_PID" ] && kill -0 "$(cat "$WPA_PID" 2>/dev/null)" 2>/dev/null; then
                WPA_ALIVE=1
            fi
            if [ "$WPA_ALIVE" -eq 0 ] && [ -x /usr/sbin/wpa_supplicant ]; then
                gen_wpa_conf "$SAVED_SSID" "$SAVED_PSK"
                rm -rf /var/run/wpa_supplicant
                # Disable USB autosuspend on WiFi dongle if supported
                [ -w "/sys/class/net/$IFACE/device/../power/control" ] && echo on > "/sys/class/net/$IFACE/device/../power/control" 2>/dev/null || true
                ifconfig "$IFACE" up 2>/dev/null || true
                /usr/sbin/wpa_supplicant -Dnl80211,wext -i "$IFACE" -c "$WPA_CONF" >/tmp/wpa.log 2>&1 &
                echo $! > "$WPA_PID"
            fi

            if [ -z "$SAVED_SSID" ]; then
                SIG="NO_CONFIG|$IFACE"
                if [ "$SIG" != "$LAST_SIG" ]; then
                    write_state "$IFACE" "NO_CONFIG" "" "" "" ""
                    LAST_SIG="$SIG"
                fi
                sleep 4
                continue
            fi

            CARRIER="$(cat "/sys/class/net/$IFACE/carrier" 2>/dev/null || echo 0)"
            OPER="$(cat "/sys/class/net/$IFACE/operstate" 2>/dev/null || echo down)"
            if [ "$CARRIER" = "1" ] || [ "$OPER" = "up" ]; then
                DHCP_ALIVE=0
                if [ -f "$DHCP_PID" ] && kill -0 "$(cat "$DHCP_PID" 2>/dev/null)" 2>/dev/null; then
                    DHCP_ALIVE=1
                fi
                if [ "$DHCP_ALIVE" -eq 0 ]; then
                    udhcpc -i "$IFACE" -s /usr/share/udhcpc/default.script -p "$DHCP_PID" -b -x hostname:ender3s1-screen >/dev/null 2>&1 || true
                fi
                IP="$(get_iface_ip "$IFACE")"
                RSSI="$(get_iface_rssi "$IFACE")"
                if [ -n "$IP" ]; then
                    DHCP_TICKS=0
                    SIG="CONNECTED|$IFACE|$SAVED_SSID|$IP|$RSSI"
                    if [ "$SIG" != "$LAST_SIG" ]; then
                        write_state "$IFACE" "CONNECTED" "$SAVED_SSID" "$SAVED_SSID" "$IP" "$RSSI"
                        LAST_SIG="$SIG"
                    fi
                    # Gateway keepalive & stall watchdog (1 ping every ~24s; auto-bounce wlan0 after 3 misses)
                    GW_TICKS=$((GW_TICKS + 1))
                    if [ "$GW_TICKS" -ge 3 ]; then
                        GW_TICKS=0
                        GW="$(route -n 2>/dev/null | awk -v dev="$IFACE" '$1=="0.0.0.0" && $8==dev {print $2; exit}')"
                        if [ -n "$GW" ]; then
                            if ping -c 1 -W 2 "$GW" >/dev/null 2>&1; then
                                GW_FAILS=0
                            else
                                GW_FAILS=$((GW_FAILS + 1))
                                if [ "$GW_FAILS" -ge 3 ]; then
                                    GW_FAILS=0
                                    stop_wifi_daemons
                                    ifconfig "$IFACE" down 2>/dev/null || true
                                    sleep 1
                                    ifconfig "$IFACE" up 2>/dev/null || true
                                    CUR_IF=""
                                    LAST_SIG=""
                                    continue
                                fi
                            fi
                        fi
                    fi
                    # Connected & stable: low-frequency poll (checks reload flag every 2s with zero forks)
                    for _w in 1 2 3 4; do
                        [ -f /tmp/wifi.reload ] && break
                        sleep 2
                    done
                    continue
                else
                    GW_TICKS=0
                    GW_FAILS=0
                    DHCP_TICKS=$((DHCP_TICKS + 1))
                    write_state "$IFACE" "DHCP" "$SAVED_SSID" "$SAVED_SSID" "" "$RSSI"
                    LAST_SIG=""
                    # If associated for >16s without DHCP lease (e.g. crypto stall), bounce interface
                    if [ "$DHCP_TICKS" -ge 8 ]; then
                        DHCP_TICKS=0
                        stop_wifi_daemons
                        ifconfig "$IFACE" down 2>/dev/null || true
                        sleep 1
                        ifconfig "$IFACE" up 2>/dev/null || true
                        CUR_IF=""
                        continue
                    fi
                fi
            else
                DHCP_TICKS=0
                GW_TICKS=0
                GW_FAILS=0
                if [ -f "$DHCP_PID" ]; then
                    kill "$(cat "$DHCP_PID" 2>/dev/null)" 2>/dev/null || true
                    rm -f "$DHCP_PID" /tmp/wifi.ip
                fi
                SIG="CONNECTING|$IFACE|$SAVED_SSID"
                if [ "$SIG" != "$LAST_SIG" ]; then
                    write_state "$IFACE" "CONNECTING" "$SAVED_SSID" "$SAVED_SSID" "" ""
                    LAST_SIG="$SIG"
                fi
            fi
            sleep 2
        done
        ;;
    *)
        echo "Usage: wifimgr {daemon|status|set <ssid> <psk>|reconnect|import-boot}"
        exit 1
        ;;
esac
EOF
chmod +x usr/bin/start-marlin usr/bin/usbmode usr/bin/wifimgr usr/share/udhcpc/default.script

# Build/install compact static ARM wpa_supplicant and RTL8188CUS firmware blobs
BUILD_DIR="$BUILD_DIR" bash "$REPO_DIR/build_wifi_tools.sh"
cp "$BUILD_DIR/wifi-tools/wpa_supplicant" usr/sbin/wpa_supplicant
chmod +x usr/sbin/wpa_supplicant
if [ -d "$REPO_DIR/firmware/rtlwifi" ]; then
    cp "$REPO_DIR/firmware/rtlwifi"/*.bin lib/firmware/rtlwifi/
fi

make -C "$REPO_DIR/apps/virtual-storage" CROSS_COMPILE=arm-linux-gnueabi-
make -C "$REPO_DIR/apps/marlin" CROSS_COMPILE=arm-linux-gnueabi-
cp "$REPO_DIR/apps/virtual-storage/virtual-storage" "$REPO_DIR/apps/marlin/marlin-ui" usr/bin/
chmod +x usr/bin/virtual-storage usr/bin/marlin-ui
mkdir -p usr/share/licenses/marlin-ui
cp "$REPO_DIR/apps/marlin/han14-OFL.txt" usr/share/licenses/marlin-ui/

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
