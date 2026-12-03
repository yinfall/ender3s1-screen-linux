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
- **🖥️ 三路控制台全天候交互**：
  启动日志直显 480×272 LCD 屏幕（`/dev/tty0`），同时支持 **10-Pin 硬件串口**（`PE7`/`PE8`，`/dev/ttyS0`）与 **USB 虚拟串口**（`/dev/ttyGS0`）**同时免密登录 Shell**——插 CH340 或直插电脑 USB 都能直接进终端！
- **💾 双分区持久化存储（Route E）**：
  提供标准 96MB MBR 镜像（FAT32 `/boot` + Ext4 `/` 可读写持久化存储），支持 `resize2fs` 自由扩展至任意大容量 SD 卡，改文件、装软件重启不丢失。
- **🔌 原生 USB 2.0 OTG 主从双模（实机验证通过）**：
  焊出主板 `J3` 隐藏焊盘即可获得高速 USB 2.0；系统内置 `usbmode` 一键切换工具，支持**虚拟串口 (CDC ACM)**、**免驱 U 盘 (Mass Storage)**、**虚拟网卡 (RNDIS)** 与 **Host 主机模式**（外接键鼠/U 盘）。
- **🤖 GitHub Actions 全自动云端构建**：
  集成 GitHub CI/CD 工作流，云端全自动编译 U-Boot、Linux 内核并打包为仅 **~7MB** 的极小 Zip 压缩包，免去本地配置工具链的繁琐步骤。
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
│   ├── 0001-u-boot-f1c100s-ender3s1-screen.patch     # U-Boot 显存Bug修复与屏幕补丁
│   └── 0002-linux-musb-fix-rx-fifo-flush-regression.patch # 修复 Linux 6.6.75 MUSB U盘 RX FIFO 丢包回归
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

### 1. 一键构建全部组件 (U-Boot / BusyBox / Linux 6.6 / SD 镜像)
```bash
./build_uboot.sh    # 下载 v2027.01-rc3 并自动应用屏幕与显存修复补丁
./build_busybox.sh  # 构建静态 BusyBox 根文件系统（内置 usbmode 工具）
./build_kernel.sh   # 下载 Linux 6.6.75 LTS 并编译内核与设备树
./build_image.sh    # 打包 96MB 双分区镜像与 ~7MB ZIP 压缩包
```

---

## 🔌 USB OTG 使用说明 (`usbmode`)

焊接引出主板 `J3` 焊盘（详见 [docs/01_hardware_pinout_and_schematics.md](docs/01_hardware_pinout_and_schematics.md#32-j3-未贴片测试焊盘全志原生-usb-20-otg-接口已实机焊线验证通过-)）后，开机默认启用 **USB 虚拟串口 (CDC ACM)**，插上电脑即可识别出免驱 COM 口。可在终端随时切换模式：

```bash
usbmode status    # 查看当前 USB 主从状态、UDC 连接状态及接入设备
usbmode serial    # 切换为 USB 虚拟串口 (/dev/ttyGS0，开机默认，支持免密登录)
usbmode udisk     # 切换为免驱 U 盘（将 SD 卡 BOOT 分区直接映射给电脑读写，stall=0 兼容 Windows）
usbmode net       # 切换为 CDC NCM USB 网卡（Win10/11 原生免驱 + 自动 DHCP，板子 IP: 192.168.7.2）
usbmode rndis     # 切换为传统 RNDIS USB 网卡（备用，IP: 192.168.7.2/24）
usbmode combo     # 二合一复合模式：默认「虚拟串口 + 免驱 U 盘」同时在线
usbmode combo net # 二合一复合模式：「虚拟串口 + CDC NCM 网卡」同时在线
usbmode combo netdisk # 二合一复合模式：「CDC NCM 网卡 + 免驱 U 盘」同时在线
usbmode host      # 切换为 Host 主机模式（外接 USB 鼠标 / 键盘 / U 盘，需 5V 供电）
usbmode off       # 停止模拟并自动重新挂载 /boot
```

---

## 💡 玩法展望与进阶改造 (Roadmap & Ideas)

这块屏幕可玩性极高，已完成与可扩展的方向包括：
- [x] **Linux 6.6 LTS 内核与 1.8 秒极速开机**
- [x] **480×272 并行 RGB LCD 屏幕终端驱动**
- [x] **Ext4 双分区读写持久化存储**
- [x] **USB OTG 焊盘引出 (J3) 与主从双模驱动**：已实机验证通过，内置 `usbmode` 支持虚拟串口、免驱 U 盘、RNDIS 网卡与 Host 外设
- [ ] **旋钮硬件接入**：通过跳线将板载旋转编码器（A/B/ENT）接入 Port E 中断引脚，配合 `uEnv.txt` 动态切换 DTB 启用 Linux `rotary-encoder` 驱动
- [ ] **LVGL 9.x 现代化 GUI 桌面**：
  - 📷 **复古电子相册**（USB 拖拽传图，平滑幻灯片）
  - 📖 **EPUB / TXT 口袋小说阅读器**（旋钮转动翻页）
  - 🖥️ **PC 硬件监视副屏**（AIDA64 / HWiNFO 电脑温度仪表盘）
  - 🖨️ **Klipper 3D 打印状态监控屏**（通过 Moonraker API 实时展示打印模型与进度）

---

## 📄 开源许可证 (License)

本项目遵循 [GPL-2.0](LICENSE) 开源许可证。
欢迎各类复刻、二次开发与改进，如有帮助请给个 ⭐️ Star！
