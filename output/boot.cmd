echo "=== Booting Marlin Screen from MicroSD Card ==="

# 1. Load zImage to 0x80c00000 (12MB offset, safely above uncompressed kernel)
load mmc 0:1 0x80c00000 zImage

# 2. Load Device Tree to 0x81300000 (19MB offset, leaves 7MB for zImage)
load mmc 0:1 0x81300000 suniv-f1c100s-licheepi-nano.dtb

# 3. Set kernel command line:
# - console=tty0: LCD screen virtual terminal
# - vt.global_cursor_default=0: hide blinking text cursor cleanly
# - clk_ignore_unused: keep LCD & display clocks running
# - consoleblank=0: disable console screen sleep
setenv bootargs "console=tty0 clk_ignore_unused consoleblank=0 vt.global_cursor_default=0"

# 4. Boot ARM Linux kernel
bootz 0x80c00000 - 0x81300000
