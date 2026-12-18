# Ender-3 S1 F1C100s Marlin Screen

将 **Creality Ender-3 S1 原厂 4.3 寸旋钮屏（全志 F1C100s，32 MB DDR1）** 改造为运行 **Mainline Linux 6.6.75 + LVGL 9.2.2 + Web/OctoPrint/Moonraker 无线打印控制台** 的智能屏，并通过原厂 10-Pin 排线（UART2 250,000 bps `VS01` 协议，双端 0.00% 精确波特率）与主板 **Marlin 2.1.3** 无缝联动。

> **双仓库架构说明**：本仓库负责屏幕端 Linux 系统、UI、Web 服务、USB OTG/WiFi 与切片配置归档；配套主板固件维护在独立 Fork 仓库中以保持对上游 Marlin 的 `rebase` 能力。
> - **屏幕端（本仓库）**：[`yinfall/ender3s1-screen-linux`](https://github.com/yinfall/ender3s1-screen-linux) — 分支 `marlin-virtual-storage`（基于 `main`）
> - **主板端（Marlin Fork）**：[`yinfall/Marlin`](https://github.com/yinfall/Marlin) — 分支 `codex/marlin-virtual-storage`（基于上游 `bugfix-2.1.x` `2fbad68483`）
> - 原电子相框 / Klipper 屏幕方案完整保留在 `feat/photo-frame` 分支。

---

## 核心特性（实机验证完成）

| 模块 | 能力与实测表现 |
| :--- | :--- |
| **竖屏 LVGL 9.2 操控界面** | 272×480 逻辑竖屏（硬件 480×272 旋转 + 局部扫描线刷屏 + 差量控件更新），空闲 CPU **0.0%**、可用内存 **7–8 MB / 21 MB**；支持本地/主板 SD/U 盘三源打印、实时调温/调参/Babystep Z、四角调平、PID/EEPROM、180° 翻转与断电续打（PLR） |
| **Web / OrcaSlicer 无线直连** | 内置极简 HTTP 服务器（同时兼容 **OctoPrint** 与 **Moonraker** 上传接口），支持网页控制台、G-code 流式上传（16 KB 固定缓冲不涨内存）、实时终端及文件管理 |
| **一键远程刷写主板固件（MCU OTA）** | 网页或 [`flash_mcu_remote.py`](./flash_mcu_remote.py) 上传 STM32 `.bin` → 经 UART2 `ActFlashMcu` 写入主板 SD 卡 `STM32F4_UPDATE/` 并自动重启刷机（实测全程 **~12 秒**） |
| **USB OTG 双角色 + 独立速率控制** | 屏幕菜单一键切换 `Net+Serial (NCM)`、`Storage+Serial (BOOT/SD)`、`Serial Only`、`USB Host (WiFi/U 盘)`；支持 **Host Speed（默认 12M FS）** 与 **Device Speed（默认 480M HS）** 独立持久化切换 |
| **USB WiFi 稳定直连（RTL8188CUS）** | 内置 Linux 6.6 `rtl8192cu`（`swenc=1` 软加密 + `4×4 KB` PIO 缓冲）+ 静态精简 `wpa_supplicant` + `wifimgr` 保活自愈看门狗；实测 ping **8.9 ms（0% 丢包）**、无线连续上传 **540–580 KB/s** 零掉线 |
| **高速 Marlin 2.1.3 联动** | 配套主板配置启用正式版 **Input Shaping (`M593`) + Smooth Linear Advance (`M900`) + `BLOCK_BUFFER_SIZE 32`**，并归档已对齐的 [OrcaSlicer 配置文件](./profiles/orcaslicer/) |

---

## 系统拓扑

```mermaid
flowchart LR
    Slicer["OrcaSlicer / 浏览器"] -->|"WiFi (12M FS, ~580 KB/s)\n或 USB NCM (192.168.7.2)"| Web["marlin-ui Web/HTTP\n(OctoPrint + Moonraker API)"]
    Web <--> VS["virtual-storage\n(Unix Socketpair)"]
    LVGL["LVGL 9.2 竖屏 UI\n(/dev/fb0)"] <--> VS
    VS <-->|"10-Pin 原厂排线\nUART2 250000 8N1 (VS01)"| MCU["Ender-3 S1 主板\nSTM32F401 Marlin 2.1.3"]
    MCU <--> Enc["原厂旋钮编码器\n(EXP3 PB15/PB12/PB14)"]
    MCU <--> SD["主板 TF 卡\n(本地打印 & MCU OTA)"]
```

---

## 快速构建（Linux / WSL）

依赖：`arm-linux-gnueabi-gcc`（已验证 Ubuntu GCC 15.2.0）、`make`、`fakeroot`、`python3`、`u-boot-tools`（`mkimage`）、`dosfstools`、`mtools`、`e2fsprogs`、`fdisk`（`sfdisk`）、`zip`、`wget`。

```bash
export BUILD_DIR="$PWD/build"

bash build_uboot.sh               # 1. 编译 U-Boot SPL + Main (patch 0001)
fakeroot bash build_busybox.sh    # 2. 编译 BusyBox、wpa_supplicant、virtual-storage、marlin-ui 并打包 rootfs.cpio.gz
bash build_kernel.sh              # 3. 编译 Linux 6.6.75 zImage + DTB (patches 0002~0005)
bash build_image.sh               # 4. 打包 96MB 双分区镜像 output/ender3s1_linux.img(.zip)
```

> 编译产物位于 `output/`（已加入 `.gitignore`，不进入 Git 历史，正式发布统一归档至 GitHub Releases）。

### 无硬件回环测试（在相邻 `Marlin` 仓库根目录运行）

```bash
LVGL_SOURCE=/abs/path/to/lvgl-v9.2.2 \
  bash buildroot/tests/virtual-storage/loopback.sh ../ender3s1_F1C100s_screen
```

---

## 完整文档目录

所有硬件逆向、系统移植、架构设计、USB/WiFi 调优与日常维护文档统一收录于 [`docs/`](./docs/README.md)：

| 编号 | 文档 | 核心内容 |
| :---: | :--- | :--- |
| **01** | [硬件逆向与引脚定义](./docs/01_hardware_pinout_and_schematics.md) | F1C100s 屏幕 PCB 逆向、10-Pin 插座、J2/J3 焊盘、供电与 40-Pin LCD |
| **02** | [U-Boot 移植与显存 Bug 修复](./docs/02_uboot_porting_and_debugging.md) | BROM 安全引导、UART2 移植、32 MB 内存 4K 显存溢出修复与 PE6 背光 |
| **03** | [串口交互与外设调试指南](./docs/03_serial_and_peripherals_guide.md) | CH340 接线防坑、U-Boot 控制台与常用底层调试命令 |
| **04** | [SD 卡镜像结构与 Rufus 烧录](./docs/04_rufus_sd_card_image_guide.md) | eGON 引导区 + 双分区 MBR 布局与安全烧录流程 |
| **05** | [Linux 6.6 内核移植与 BusyBox](./docs/05_linux_kernel_porting_and_rootfs.md) | 内核裁剪、DTS 适配、SimpleFB 时钟门控修复与 Initramfs 打包 |
| **06** | [Marlin 虚拟存储与双仓架构](./docs/06_marlin_virtual_storage_architecture.md) | `VS01` 协议、LVGL/Web 架构、一键 MCU OTA、配套 Marlin 编译与 EEPROM 校准 |
| **07** | [USB OTG 双角色、WiFi 与速率调优](./docs/07_usb_otg_wifi_and_speed_tuning.md) | Host 12M / Device 480M 工程原理、补丁 `0002`–`0005` 详解、RTL8188CUS 配网与局域网代理 |
| **08** | [OrcaSlicer 配置归档与运维排错](./docs/08_orcaslicer_profiles_and_maintenance.md) | 切片配置导入与热床原点校准、TF 卡无损扩容、无线 OTA 更新屏幕与常见故障排查 |

---

## 仓库目录速览

```text
ender3s1-screen-linux/
├── apps/
│   ├── marlin/                  # LVGL 9.2 竖屏 UI + 内置 Web/OctoPrint/Moonraker 服务器
│   └── virtual-storage/         # UART2 500kbaud VS01 虚拟存储守护进程
├── docs/                        # 完整逆向、架构、构建、调优与运维知识库 (01~08)
├── firmware/rtlwifi/            # RTL8188CUS WiFi 固件 (rtl8192cufw*.bin)
├── output/boot.cmd              # U-Boot 启动脚本源码 (二进制产物不进 Git)
├── patches/                     # U-Boot (0001) 与 Linux 6.6.75 (0002~0005) 独立非重叠补丁集
├── profiles/orcaslicer/         # 已实测验证的 OrcaSlicer 机器与高速工艺配置
├── build_uboot.sh               # U-Boot 构建脚本
├── build_wifi_tools.sh          # 静态 ARM wpa_supplicant / wpa_cli 构建脚本
├── build_busybox.sh             # BusyBox + rootfs + usbmode/wifimgr + 应用打包脚本
├── build_kernel.sh              # Linux 6.6.75 内核 + 内嵌 Initramfs + DTB 构建脚本
├── build_image.sh               # 96 MB 双分区 SD 卡镜像打包脚本
├── flash_mcu_remote.py          # 一键无线/有线远程刷写 STM32 主板固件工具
└── suniv-f1c100s-licheepi-nano.dts  # F1C100s 设备树 (32MB DDR1, UART2, USB OTG, SimpleFB)
```
