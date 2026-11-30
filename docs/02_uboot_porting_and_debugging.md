# 02 - U-Boot 移植与显存致命 Bug 修复 (U-Boot Porting & Framebuffer Fix)

本文档记录基于主线 Mainline U-Boot（2027.01-rc3 版本）在创想三维 Ender 3 S1 屏幕主板上的完整适配过程、串口重定向修改，以及排查全志通用驱动在 32MB 内存芯片上显存溢出致命崩溃的完整分析。

---

## 1. 全志 F1C100s BROM 启动机制与安全原则

F1C100s 上电后由片内只读的 BROM（Boot ROM）固化程序接管，其硬件固化的引导顺序如下：
1. **优先检测 MicroSD 卡（MMC0）**：读取 SD 卡第 16 扇区（偏移 `8KB` 处，即 `0x2000` 偏移）。如果存在合法的 `eGON.BT0` 校验头，则直接加载 SD 卡中的 SPL 引导程序执行。
2. **第二顺序检测板载 SPI NOR Flash**：只有在 MicroSD 卡未插入或 8KB 处无有效引导程序时，才会读取板载 SPI Flash。
3. **第三顺序进入 USB FEL 模式**：两者均无有效固件时，开启 USB 升级等待。

### 零风险原则 (Zero-Brick Guarantee)
**只要我们通过 MicroSD 卡引导系统，原厂 SPI NOR Flash 芯片（U3）中的原始出厂系统就完全不会被擦除或修改！**
一旦拔出 SD 卡重新上电，屏幕板会立即无缝恢复为出厂状态，零砖机风险。

---

## 2. 编译环境与工具链配置

在 Windows 11 的 WSL2（Ubuntu 26.04）中搭建交叉编译环境：

```bash
sudo apt update
sudo apt install -y build-essential gcc-arm-linux-gnueabi bison flex swig \
                    libssl-dev device-tree-compiler u-boot-tools parted dosfstools python3-setuptools
```

- **目标架构**：ARM926EJ-S（ARMv5TE 架构，软浮点模式 `arm-linux-gnueabi`）
- **U-Boot 源码基线**：Mainline U-Boot Git master 分支

---

## 3. UART2 控制台移植 (10-Pin 插座支持)

主线 U-Boot 的 `licheepi_nano_defconfig` 默认只支持基于 `PE0`/`PE1` 的 UART0。由于屏幕外壳 10-Pin 插座连接的是 **`PE7` / `PE8` (`UART2`)**，必须进行以下底层修改：

### 3.1 补充 SPL 阶段 UART2 引脚复用
在 `arch/arm/mach-sunxi/board.c` 的 `sunxi_gpio_init()` 函数中：

```c
#elif CONFIG_CONS_INDEX == 3 && defined(CONFIG_MACH_SUNIV)
	sunxi_gpio_set_cfgpin(SUNXI_GPE(7), 3); /* UART2_TX */
	sunxi_gpio_set_cfgpin(SUNXI_GPE(8), 3); /* UART2_RX */
	sunxi_gpio_set_pull(SUNXI_GPE(8), SUNXI_GPIO_PULL_UP);
```

### 3.2 修改设备树 (DTS) 默认控制台
在 `dts/upstream/src/arm/allwinner/suniv-f1c100s-licheepi-nano.dts` 中：

```dts
aliases {
	mmc0 = &mmc0;
	serial0 = &uart2;  /* 绑定 UART2 为 serial0 */
	serial1 = &uart0;
	spi0 = &spi0;
};

chosen {
	stdout-path = "serial0:115200n8";
};

&uart2 {
	pinctrl-names = "default";
	pinctrl-0 = <&uart2_pe_pins>;
	status = "okay";
};
```

在 `.config` 中配置：
```ini
CONFIG_CONS_INDEX=3
CONFIG_SPECIFY_CONSOLE_INDEX=y
```

---

## 4. 核心排错：全志通用显示驱动 31.6MB 显存溢出崩溃

在初步编译并开启 `CONFIG_VIDEO_SUNXI=y` 后，U-Boot 启动卡死在以下位置：

```
U-Boot SPL 2027.01-rc3 ...
DRAM: 32 MiB
Trying to boot from MMC1

U-Boot 2027.01-rc3 ... Allwinner Technology
CPU:   Allwinner F Series (SUNIV)
Model: Lichee Pi Nano
DRAM:  32 MiB
<卡死在 DRAM 打印后，无任何后续输出>
```

### 4.1 崩溃机理排查
查阅 U-Boot 启动生命周期代码 `common/board_f.c`：
1. 打印 `DRAM: 32 MiB` 之后，U-Boot 调用 `reserve_video()` 为显示驱动分配显存缓冲区。
2. 跟踪至全志显示驱动 `drivers/video/sunxi/sunxi_display.c`：
   ```c
   /* drivers/video/sunxi/sunxi_display.c 原始代码 */
   #define LCD_MAX_WIDTH		3840
   #define LCD_MAX_HEIGHT		2160
   #define LCD_MAX_LOG2_BPP	VIDEO_BPP32

   static int sunxi_de_bind(struct udevice *dev)
   {
       struct video_uc_plat *plat = dev_get_uclass_plat(dev);
       plat->size = LCD_MAX_WIDTH * LCD_MAX_HEIGHT * VNBYTES(LCD_MAX_LOG2_BPP);
       return 0;
   }
   ```
3. **显存计算**：
   $$3840 \times 2160 \times 4\text{ 字节} = 33,177,600\text{ 字节} \approx 31.64\text{ MiB}$$
4. **内存枯竭与指针溢出**：
   F1C100s 整颗芯片**总共仅有 32 MiB 内存**！
   `reserve_video()` 在内存顶端尝试扣除 31.64 MiB 空间，导致随后的 `reserve_uboot()`（U-Boot 自身代码段）重定位目标地址直接跌破 `0x80000000`（进入未映射的物理死区），CPU 触发内存总线异常，瞬间死锁！

### 4.2 修复代码
修改 `drivers/video/sunxi/sunxi_display.c`，针对 `CONFIG_MACH_SUNIV` 限制最大分配尺寸：

```c
/* drivers/video/sunxi/sunxi_display.c 修复后代码 */
/* Maximum LCD size we support */
#ifdef CONFIG_MACH_SUNIV
#define LCD_MAX_WIDTH		800
#define LCD_MAX_HEIGHT		480
#else
#define LCD_MAX_WIDTH		3840
#define LCD_MAX_HEIGHT		2160
#endif
#define LCD_MAX_LOG2_BPP	VIDEO_BPP32
```

- 修复后显存占用降低至：`800 × 480 × 4 = 1.46 MiB`。
- 剩余可用系统内存达 **30.5 MiB**，系统得以正常完成代码重定位与硬件外设探测！

---

## 5. LCD 并行 RGB 显示与背光时序配置

修改 U-Boot `.config` 增加如下核心参数：

```ini
CONFIG_VIDEO_SUNXI=y
CONFIG_VIDEO_LCD_PANEL_PARALLEL=y
CONFIG_VIDEO_LCD_MODE="x:480,y:272,depth:18,pclk_khz:9000,le:40,ri:40,up:8,lo:8,hs:1,vs:1,sync:3,vmode:0"
CONFIG_VIDEO_LCD_BL_EN="PE6"
CONFIG_VIDEO_LCD_DCLK_PHASE=1
CONFIG_VIDEO_DT_SIMPLEFB=y
CONFIG_VIDEO_LOGO=y
```

- **`CONFIG_VIDEO_LCD_MODE` 时序解析**：
  - `x:480, y:272`：屏幕物理分辨率
  - `depth:18`：18-bit 并行 RGB（RGB666）
  - `pclk_khz:9000`：像素时钟频率 9.0 MHz
  - `le:40, ri:40`：水平前沿 (HFP) 与后沿 (HBP)
  - `up:8, lo:8`：垂直前沿 (VFP) 与后沿 (VBP)
  - `hs:1, vs:1`：水平与垂直同步脉宽
  - `sync:3`：同步极性控制
- **`CONFIG_VIDEO_LCD_BL_EN="PE6"`**：U-Boot 开机自动将 `PE6` 拉高，点亮背光升压 IC。
- **`CONFIG_VIDEO_DT_SIMPLEFB=y`**：为后续 Linux 系统传递活跃显存帧缓冲，实现无缝显示接管。

---

## 6. MicroSD 卡镜像生成与烧录

### 6.1 生成带 MBR 分区表的 32MB 磁盘镜像
在 WSL 中构建标准 SD 卡镜像文件：

```bash
# 1. 创建 32MB 空镜像
dd if=/dev/zero of=sdcard_uboot.img bs=1M count=32

# 2. 写入 MBR 分区表（从 1MB 偏移开始创建 FAT32 分区）
parted -s sdcard_uboot.img mklabel msdos
parted -s sdcard_uboot.img mkpart primary fat32 1MiB 31MiB

# 3. 将编译好的 U-Boot（含 SPL 与 U-Boot 实体）写入 8KB 偏移处
dd if=u-boot/u-boot-sunxi-with-spl.bin of=sdcard_uboot.img bs=1k seek=8 conv=notrunc
```

### 6.2 快速烧录工具脚本 (burn_sd.bat)
在工作区根目录中提供 [burn_sd.bat](file:///D:/AIworkspace/ender3s1_F1C100s_screen/burn_sd.bat)，利用 Windows 下 Git 内置的 `dd.exe` 直接向物理磁盘写入：

```bat
"D:\Software\Git\usr\bin\dd.exe" if=u-boot/u-boot-sunxi-with-spl.bin of=\\.\PhysicalDrive%DISK_NUM% bs=1k seek=8 status=progress
```
*注：写入过程无需格式化或重建整个 SD 卡，写入耗时仅需 1 秒。*
