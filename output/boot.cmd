echo "=== Booting Linux from MicroSD Card (Ext4 Persistent Storage) ==="

# 1. Load zImage to 0x80c00000 (12MB offset, safely above uncompressed kernel)
load mmc 0:1 0x80c00000 zImage

# 2. Load Device Tree to 0x81300000 (19MB offset, leaves 7MB for zImage)
load mmc 0:1 0x81300000 suniv-f1c100s-licheepi-nano.dtb

# 3. Set kernel command line:
# - console=ttyS0,115200: UART2 on PE7/PE8 is ttyS0
# - console=tty0: LCD screen virtual terminal
# - root=/dev/mmcblk0p2: Ext4 persistent rootfs on SD partition 2
# - rootwait: wait for SD card detection
# - rw: mount root filesystem as read-write
# - clk_ignore_unused: keep LCD & display clocks running
# - consoleblank=0: disable console screen sleep
setenv bootargs "console=ttyS0,115200 earlyprintk console=tty0 root=/dev/mmcblk0p2 rootwait rw clk_ignore_unused consoleblank=0"

# 4. Boot ARM Linux kernel
bootz 0x80c00000 - 0x81300000
