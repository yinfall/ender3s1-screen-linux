echo "=== Booting Linux Kernel from MicroSD Card ==="

# 1. Load zImage to 0x80c00000 (12MB offset, safely above uncompressed kernel)
load mmc 0:1 0x80c00000 zImage

# 2. Load Device Tree to 0x81200000 (18MB offset)
load mmc 0:1 0x81200000 suniv-f1c100s-licheepi-nano.dtb

# 3. Set kernel command line:
# - console=ttyS0,115200: UART2 on PE7/PE8 is ttyS0
# - console=tty0: LCD screen virtual terminal
# - clk_ignore_unused: keep LCD & display clocks running
# - consoleblank=0: disable console screen sleep
# - rdinit=/init: launch Busybox initramfs shell
setenv bootargs "console=ttyS0,115200 earlyprintk console=tty0 clk_ignore_unused consoleblank=0 rdinit=/init rw"

# 4. Boot ARM Linux kernel
bootz 0x80c00000 - 0x81200000
