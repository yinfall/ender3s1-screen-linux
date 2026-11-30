# 05 - Linux 6.6 LTS 内核移植与 BusyBox 文件系统指南

本文档系统性记录为 Creality Ender 3 S1 4.3寸显示屏主板（全志 F1C100s，ARM926EJ-S 内核，内置 32MB DDR1 内存）移植 Mainline Linux 6.6 LTS 内核、设备树（DTS）修补、SimpleFB 显示驱动与 BusyBox 根文件系统的全套工程实践。

---

## 1. 硬件资源约束与内核架构设计

全志 F1C100s 具有特殊的硬件架构：
- **CPU**：ARM926EJ-S（ARMv5TEJ 指令集），单核，主频 408MHz
- **内存**：SIP 封装内置 32 MiB DDR1 内存（物理基址 `0x80000000` ~ `0x82000000`）
- **显存占用**：480×272×32bpp Framebuffer 占用约 512KB（位于 `0x81E00000`）
- **实际可用物理内存**：约 30 MiB
- **通信接口**：10-Pin 排线引出 UART2（`PE7`/`PE8`），测试焊盘 J2 为 UART0（`PE1`）

基于上述资源限制，内核采用以下定制化设计：
1. **体积与编译优化**：内核以 `sunxi_defconfig` 为基准，仅保留 ARMv5 (`CONFIG_ARCH_MULTI_V5=y`)，关闭 ARMv7；编译优化级别开启 `-Os`（`CONFIG_CC_OPTIMIZE_FOR_SIZE=y`）。
2. **纯内置内存系统（Built-in Initramfs）**：将静态编译的 BusyBox 根文件系统（1.2MB）直接压入内核镜像中（`CONFIG_INITRAMFS_SOURCE`），实现秒级启动（约 1.8 秒进终端），无需依赖复杂的分区挂载。

---

## 2. 关键故障复盘与解决方案（经验库）

在移植过程中，曾遇到以下经典坑点，现已彻底攻关并记录如下：

### 2.1 故障 1：`Starting kernel ...` 后静默卡死
- **根本原因 1（设备树缺失内存节点）**：
  原始的 `suniv-f1c100s-licheepi-nano.dts` 没有定义 `memory` 节点。内核在 `setup_arch()` 扫描内存时发现总内存为 0 字节，在 `paging_init()` 申请页表时触发了 early alloc panic。
- **根本原因 2（8250 驱动不尊重 `aliases` 导致串口错位）**：
  Linux 的 Synopsys DesignWare 8250 驱动（`8250_dw.c`）按照设备树扫描顺序给串口分配设备号。芯片内的 `uart0` 排在前面，被分配为 `/dev/ttyS0`，而排线上的 `uart2` 被分配为 `/dev/ttyS1`。`bootargs` 指定 `console=ttyS0` 导致所有输出全被打到了悬空的 J2 测试焊盘上，排线完全静音！
- **修复措施**：
  1. 在设备树根节点添加物理内存定义：
     ```dts
     memory@80000000 {
         device_type = "memory";
         reg = <0x80000000 0x02000000>; /* 32 MiB DDR1 */
     };
     ```
  2. 显式禁用 `&uart0` 和 `&uart1`（`status = "disabled";`），使 `uart2` 成为系统中唯一使能的串口，从而无条件锁定为 `/dev/ttyS0`！
  3. 开启 `CONFIG_DEBUG_LL=y` 和 `CONFIG_EARLY_PRINTK=y`，底层物理锁死 UART2 地址（`0x01c25800`），实现开机汇编级硬件直通输出。

### 2.2 故障 2：进入 Linux 后每 5 秒重启一次（Panic）
- **现象**：串口能打印启动日志，但在 1.9 秒处出现：
  `Warning: unable to open an initial console.`
  `VFS: Unable to mount root fs on unknown-block(0,0): error -6`
  `Kernel panic - not syncing`
- **根本原因**：
  1. 内核挂载 initramfs 后按规范执行 `/init`。原 rootfs 缺少标准 `/init`，内核误判没有内存系统，转而去挂载磁盘块设备（寻找 `root=` 参数）；由于未传递根磁盘参数，内核触发 Panic。
  2. 启动参数中带有 `panic=5`，导致内核 Panic 后 5 秒自动重启。
- **修复措施**：
  1. 在 rootfs 根目录下创建标准的可执行 `/init` 脚本，负责挂载 `/proc`、`/sys`、`/dev`、`/tmp` 并接管 PID 1 启动。
  2. 静态预建 `/dev/console`（c 5 1）和 `/dev/null`（c 1 3）。
  3. 启动参数中显式指定 `rdinit=/init`。

### 2.3 故障 3：开机过程屏幕正常，启动后瞬间“花屏”
- **现象**：启动阶段屏幕能清晰显示两只 Linux 小企鹅 Logo 和内核启动文本，但在进入终端的前一刻突然变成彩色条纹/雪花屏。
- **根本原因（时钟门控切断）**：
  日志在 1.89 秒处出现 `clk: Disabling unused clocks`。U-Boot 已经配置好了 TCON0 与 DE 的像素时钟（`CLK_TCON`、`CLK_DE_BE` 等）。但因为设备树的 SimpleFB 节点没有声明这些时钟，Linux 通用时钟框架（CCF）在完成启动前将这组被视作“无人使用”的时钟直接关闭以节电。TCON 控制器失去时钟信号后，LCD 面板时序错乱，变成雪花屏。
- **修复措施**：
  1. 在设备树 `framebuffer-lcd0` 节点中完整绑定显示时钟树：
     ```dts
     framebuffer-lcd0 {
         compatible = "allwinner,simple-framebuffer", "simple-framebuffer";
         allwinner,pipeline = "de_be0-lcd0";
         clocks = <&ccu CLK_BUS_LCD>, <&ccu CLK_BUS_DE_BE>, <&ccu CLK_DE_BE>,
                  <&ccu CLK_TCON>, <&ccu CLK_DRAM_DE_BE>;
         status = "okay";
     };
     ```
  2. 启动参数中追加 `clk_ignore_unused consoleblank=0` 作为双保险，确保显示时钟常驻、屏幕不休眠。

---

## 3. 最终设备树配置（DTS 关键摘录）

文件位置：`suniv-f1c100s-licheepi-nano.dts`

```dts
/ {
	model = "Creality Ender 3 S1 Screen";
	compatible = "creality,ender3s1-screen", "allwinner,suniv-f1c100s";

	memory@80000000 {
		device_type = "memory";
		reg = <0x80000000 0x02000000>; /* 32 MiB DDR1 */
	};

	aliases {
		mmc0 = &mmc0;
		serial0 = &uart2;
		spi0 = &spi0;
	};

	chosen {
		#address-cells = <1>;
		#size-cells = <1>;
		ranges;
		stdout-path = "serial0:115200n8";

		framebuffer-lcd0 {
			compatible = "allwinner,simple-framebuffer", "simple-framebuffer";
			allwinner,pipeline = "de_be0-lcd0";
			clocks = <&ccu CLK_BUS_LCD>, <&ccu CLK_BUS_DE_BE>, <&ccu CLK_DE_BE>,
				 <&ccu CLK_TCON>, <&ccu CLK_DRAM_DE_BE>;
			status = "okay";
		};
	};
};

&pio {
	uart2_pe_pins: uart2-pe-pins {
		pins = "PE7", "PE8";
		function = "uart2";
	};
};

&uart0 {
	status = "disabled";
};

&uart1 {
	status = "disabled";
};

&uart2 {
	pinctrl-names = "default";
	pinctrl-0 = <&uart2_pe_pins>;
	status = "okay";
};
```

---

## 4. 引导参数与内存加载图（`boot.cmd`）

```uboot
echo "=== Booting Linux Kernel from MicroSD Card ==="

# 1. 载入内核至 0x80C00000 (12MB 偏移，避开 0x80008000~0x80AA8000 解压区)
load mmc 0:1 0x80c00000 zImage

# 2. 载入设备树至 0x81200000 (18MB 偏移)
load mmc 0:1 0x81200000 suniv-f1c100s-licheepi-nano.dtb

# 3. 设置启动参数
setenv bootargs "console=ttyS0,115200 earlyprintk console=tty0 clk_ignore_unused consoleblank=0 rdinit=/init rw"

# 4. 启动内核
bootz 0x80c00000 - 0x81200000
```

---

## 5. 项目构建脚本说明

| 脚本 | 描述 |
| :--- | :--- |
| `build_busybox.sh` | 自动下载、静态编译 BusyBox 1.36.1 并打包 `rootfs.cpio.gz` |
| `build_kernel.sh` | 自动编译 Linux 6.6 LTS 内核、注入 Initramfs 与 DTS，生成 `zImage` 与 `dtb` |
| `build_image.sh` | 自动将 SPL、U-Boot、内核、设备树和引导脚本打包为 64MB Rufus 烧录镜像 |
