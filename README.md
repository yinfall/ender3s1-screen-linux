# Ender-3 S1 Screen Linux (Allwinner F1C100s)

[![Linux](https://img.shields.io/badge/Linux-6.6.75%20LTS-brightgreen.svg)](https://www.kernel.org/)
[![U-Boot](https://img.shields.io/badge/U--Boot-2027.01--rc3-blue.svg)](https://www.denx.de/wiki/U-Boot)
[![SoC](https://img.shields.io/badge/SoC-Allwinner%20F1C100s%20(ARM9)-orange.svg)](https://linux-sunxi.org/F1C100s)
[![Display](https://img.shields.io/badge/Display-4.3%22%20480%C3%97272%20RGB-purple.svg)]()
[![License](https://img.shields.io/badge/License-GPL%202.0-red.svg)](LICENSE)

将 **Creality 创想三维 Ender 3 S1 / S1 Pro 3D 打印机闲置的 4.3 寸旋钮屏（全志 F1C100s 方案，PCB Rev 1.4）** 彻底改造为一台**极速开机（1.8秒）、自带全彩 LCD 屏幕与 Ext4 持久化存储的独立嵌入式 Linux 掌上微型电脑**！

---

<img width="2275" height="1280" alt="de251c702ef8a214e5dd3e9aee5bf555" src="https://github.com/user-attachments/assets/73c398c3-1abe-4456-a073-a251e705db55" />

## 🌟 核心亮点 (Key Features)

- **🛡️ 100% 零拆机、零刷 Flash、无损还原**：
  利用全志 F1C100s 芯片原生的 BROM 启动机制，**完全不碰原厂板载 SPI NOR Flash 固件**！插上 MicroSD 卡即开机进入 Linux；拔掉卡插回打印机，**它依旧是完好如初的原装打印机屏幕**！
- **⚡ 1.8 秒秒级极速开机**：
  经过深度裁剪调优的 Linux 6.6.75 LTS 内核，从上电到出现交互式 `#` 终端提示符仅需 **1.8 秒**！
- **🖥️ 双控制台全天候交互**：
  屏幕就是终端！通过 Linux SimpleFB 与原生 PWM 背光控制，启动日志直显 480×272 LCD 屏幕（`/dev/tty0`），同时在 10-Pin 排针引脚（`PE7`/`PE8`）输出 115200 波特率的交互式串口终端（`/dev/ttyS0`）。
- **💾 双分区持久化存储（Route E）**：
  提供标准 96MB MBR 镜像（FAT32 `/boot` + Ext4 `/` 可读写持久化存储），支持 `resize2fs` 自由扩展至任意大容量 SD 卡，改文件、装软件重启不丢失。
- **🤖 GitHub Actions 全自动云端构建**：
  集成 GitHub CI/CD 工作流，云端全自动编译 U-Boot、Linux 内核并打包为仅 **6.1MB** 的极小 Zip 压缩包，免去本地配置工具链的繁琐步骤。
- **🖱️ Rufus 一键傻瓜式烧录**：
  开箱即用，无需编写复杂的 Linux 命令行或 dd 刷盘脚本，普通 Windows 用户打开 Rufus 点一下即可完成烧录（Rufus 原生支持直接选择 zip 包）。

---

## 🛠️ 硬件参数与引脚图解 (Hardware Pinout)

- **主控 SoC**：Allwinner F1C100s（ARM926EJ-S 内核，内置 32MB DDR1 内存）
- **显示屏**：4.3 英寸并行 RGB TFT 液晶屏（480×272 分辨率，24位全彩，驱动 IC 位于主板）
- **板载存储**：MicroSD (TF) 卡槽（MMC0）+ 16MB SPI Flash
- **供电输入**：5V 直流（整机工作功耗仅约 0.6W ~ 1.1W）

### 10-Pin 屏幕插座完整定义（面朝插座）

```
       +---------------------+
 Row 1 | [ 5V ]       [ GND ]|  (左: 5V 主供电, 右: GND)
 Row 2 | [  A ]       [  B  ]|  (旋转编码器 A 相 / B 相)
 Row 3 | [BEEP]       [ ENT ]|  (蜂鸣器驱动 / 编码器按下按键)
 Row 4 | [DOUT]       [ DIN ]|  (核心串口！DOUT -> PE7/UART2_TX, DIN -> PE8/UART2_RX)
 Row 5 | [ NC ]       [ NC  ]|  (空脚)
       +----------\ /--------+
                  缺口
```

> **详细逆向图解**请参见：[docs/01_hardware_pinout_and_schematics.md](docs/01_hardware_pinout_and_schematics.md)  
> **PCB 对照图**请查看：[docs/images/pinout_guide.png](docs/images/pinout_guide.png)

---

## 🚀 1分钟快速上手 (Quick Start)

### 1. 准备材料
- 一张任意容量的 MicroSD (TF) 卡（推荐 512MB ~ 64GB）
- 读卡器
- USB-TTL 串口模块（如 CH340 / CP2102 / FT232R，3.3V 逻辑电平）
- 5V 电源（可直接取电脑 USB 5V）

### 2. 烧录系统镜像
1. 下载本项目预编译好的完整镜像：[output/ender3s1_linux.img](output/ender3s1_linux.img)（约 96MB）；
2. 插入 MicroSD 卡，打开 [Rufus](https://rufus.ie/)；
3. **设备**选择你的 MicroSD 卡；
4. **引导类型选择**点击“选择”，右下角文件类型切换为 `所有文件 (*.*)`，选中 `ender3s1_linux.img`；
5. 点击**“开始”**，等待 10 秒提示完成。

### 3. 接线与开机
1. 将 5V 和 GND 分别接至 10-Pin 插座的 **Row 1**；
2. 将 USB-TTL 的 **RXD** 连至 **Row 4 DOUT**（PE7），**TXD** 连至 **Row 4 DIN**（PE8）；
3. 插入烧录好的 MicroSD 卡，上电！
4. **效果**：
   - LCD 屏幕背光自动点亮，U-Boot 图标出现，随后进入 Linux 启动日志滚动；
   - 1.8 秒后，屏幕与串口终端同时弹出 BusyBox 交互式 `#` 终端！

---

## 📂 项目结构 (Repository Structure)

```
.
├── .github/workflows/
│   └── build.yml                        # GitHub Actions 全自动云端构建与 Release
├── docs/                                # 完整逆向与移植工程全套文档
│   ├── 01_hardware_pinout_and_schematics.md  # 硬件引脚、供电与芯片反向工程
│   ├── 02_uboot_porting_and_debugging.md     # U-Boot 显存溢出致命Bug攻坚
│   ├── 03_serial_and_peripherals_guide.md    # 串口调试与外设陷阱排除
│   ├── 04_rufus_sd_card_image_guide.md       # 镜像分区结构与 Rufus 烧录指南
│   ├── 05_linux_kernel_porting_and_rootfs.md # Linux 6.6 LTS 裁剪与文件系统
│   └── images/                               # 高清 PCB 实物与走线参考照片
├── patches/                             # 针对源码的精准 Git 补丁
│   └── 0001-u-boot-f1c100s-ender3s1-screen.patch # U-Boot 显存Bug修复与屏幕补丁
├── output/                              # 预编译全套二进制与产物
│   ├── ender3s1_linux.img               # 96MB 双分区标准烧录镜像（开箱即用）
│   ├── u-boot-sunxi-with-spl.bin        # 适配本屏幕的 U-Boot 引导程序
│   ├── zImage                           # Linux 6.6.75 LTS 极速启动内核
│   ├── suniv-f1c100s-licheepi-nano.dtb  # 适配 480x272 与背光 PWM 的设备树
│   └── boot.scr                         # U-Boot 自动化引导脚本
├── build_uboot.sh                       # U-Boot 自动化下载与打补丁构建脚本
├── build_kernel.sh                      # Linux 内核一键构建脚本
├── build_busybox.sh                     # 极简 BusyBox Rootfs 构建脚本
├── build_image.sh                       # 双分区 SD 卡镜像自动打包与压缩脚本
├── LICENSE                              # GPL-2.0 开源许可证
└── README.md                            # 本说明文档
```

---

## 🔧 从源码构建 (Build from Source)

环境要求：Ubuntu 20.04 / 22.04 LTS 或 WSL2，安装交叉编译工具链：
```bash
sudo apt-get install -y gcc-arm-linux-gnueabi build-essential git bison flex libssl-dev bc
```

### 1. 编译 U-Boot (包含显存修复与屏幕适配)
```bash
git clone https://source.denx.de/u-boot/u-boot.git -b v2027.01-rc3
cd u-boot
git apply ../patches/0001-u-boot-f1c100s-ender3s1-screen.patch
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- licheepi_nano_defconfig
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- -j$(nproc)
# 产物：u-boot-sunxi-with-spl.bin
```

### 2. 编译 Linux 内核
```bash
git clone https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git -b linux-6.6.y
cd linux
# 应用本项目 build_kernel.sh 并在 arch/arm/boot/dts/allwinner/ 替换设备树
./build_kernel.sh
# 产物：zImage, suniv-f1c100s-licheepi-nano.dtb
```

### 3. 生成完整双分区 SD 镜像
```bash
./build_image.sh
# 自动生成 output/ender3s1_linux.img
```

---

## 💡 玩法展望与进阶改造 (Roadmap & Ideas)

这块屏幕可玩性极高，已规划或可扩展的方向包括：
- [x] **Linux 6.6 LTS 内核与 1.8 秒极速开机**
- [x] **480×272 并行 RGB LCD 屏幕终端驱动**
- [x] **Ext4 双分区读写持久化存储**
- [ ] **旋钮硬件接入**：通过 3 根跳线将板载旋转编码器（A/B/ENT）接入 F1C100s GPIO，启用 Linux `rotary-encoder` 驱动实现机械滚轮翻页
- [ ] **USB OTG 焊盘引出 (J3)**：焊出 D+/D-，支持 USB 模拟 U 盘（免驱拷照片）、USB 虚拟串口及 USB WiFi 网卡
- [ ] **LVGL 9.x 现代化 GUI 桌面**：
  - 📷 **复古电子相册**（USB 拖拽传图，平滑幻灯片）
  - 📖 **EPUB / TXT 口袋小说阅读器**（旋钮转动翻页）
  - 🖥️ **PC 硬件监视副屏**（AIDA64 / HWiNFO 电脑温度仪表盘）
  - 🖨️ **Klipper 3D 打印状态监控屏**（通过 Moonraker API 实时展示打印模型与进度）

---

## 📄 开源许可证 (License)

本项目遵循 [GPL-2.0](LICENSE) 开源许可证。
欢迎各类复刻、二次开发与改进，如有帮助请给个 ⭐️ Star！
