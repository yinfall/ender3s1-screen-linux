# Creality Ender-3 S1 屏幕主板 (全志 F1C100s) 工程知识库

本目录系统记录了 **Creality Ender-3 S1 原厂 4.3 寸显示屏（全志 F1C100s SoC，PCB Rev 1.4）** 从硬件逆向、U-Boot 与 Mainline Linux 6.6 LTS 移植，到 Marlin `VS01` 虚拟存储、LVGL 竖屏操控、Web/OrcaSlicer 无线打印、USB OTG/WiFi 速率调优以及日常运维排错的完整技术文档。

---

## 文档总览

### 第一部分：底层硬件逆向与系统移植（基础篇）

1. **[01_硬件逆向与引脚定义](./01_hardware_pinout_and_schematics.md)**
   - F1C100s 核心元器件拓扑、10-Pin 屏幕插座引脚定义
   - 板载测试焊盘（J2 UART0、J3 USB OTG / FEL）与供电/背光升压电路（U12 / PE6）
   - 4.3 寸 480×272 并行 RGB 面板规格与 40-Pin FPC 引脚

2. **[02_U-Boot 移植与显存 Bug 修复](./02_uboot_porting_and_debugging.md)**
   - F1C100s BROM SD 卡优先安全引导机制（不破坏原厂 SPI Flash）
   - UART2（PE7/PE8）移植、32 MB 内存 4K 显存溢出致命 Bug 修复与背光配置

3. **[03_串口交互与外设调试指南](./03_serial_and_peripherals_guide.md)**
   - CH340 模块反标排查、启动阶段异常字符处理与 U-Boot 调试命令

4. **[04_SD 卡镜像制作与 Rufus 烧录指南](./04_rufus_sd_card_image_guide.md)**
   - eGON 引导扇区（Sector 16）+ FAT32 `/boot` + EXT4 `/mnt/cache` 分区结构
   - Rufus / BalenaEtcher 烧录步骤与防误写规范

5. **[05_Linux 内核移植与 BusyBox 文件系统指南](./05_linux_kernel_porting_and_rootfs.md)**
   - Linux 6.6.75 LTS ARM926EJ-S (`-Os`) 裁剪策略与内存优化
   - 设备树（DTS）修补、SimpleFB 时钟门控花屏修复与内置 Initramfs 启动链

### 第二部分：Marlin 智能屏系统、无线与运维（应用篇）

6. **[06_Marlin 虚拟存储与双仓架构指南](./06_marlin_virtual_storage_architecture.md)**
   - 屏幕仓库与 `yinfall/Marlin` (`codex/marlin-virtual-storage`) 的双仓分工与版本对应
   - UART2 500,000 bps `VS01` 协议、LVGL 9.2 竖屏性能优化与 Web/OctoPrint/Moonraker 接口
   - 一键远程刷写 STM32 主板固件（MCU OTA）、配套 Marlin 高速固件构建与 EEPROM 校准清单

7. **[07_USB OTG 双角色、WiFi 与速率调优指南](./07_usb_otg_wifi_and_speed_tuning.md)**
   - `usbmode` 全部模式（`net` / `serial` / `udisk` / `host`）与 `Host Speed / Device Speed` 独立控制
   - **深度排错复盘**：F1C100s `sunxi-musb` 480 Mbps `ep2 RX three-strikes` 根因解析与 12 Mbps 甜点方案
   - 内核补丁 `0002`–`0005` 逐项说明、RTL8188CUS 配网、`wifimgr` 自愈看门狗与可选 Nginx 代理

8. **[08_OrcaSlicer 配置归档与运维排错手册](./08_orcaslicer_profiles_and_maintenance.md)**
   - 已归档的 OrcaSlicer 机器/高速工艺配置导入方法与 10 mm / 8 mm 热床原点对齐原理
   - 自适应快速调平（`G29 S7200`）与纯 `M420 S1` 无调平配置使用规范
   - 屏幕 TF 卡 `/mnt/cache` 无损扩容、无线/NCM 更新 `zImage` 流程与高频故障排错清单

---

## 硬件逆向参考图例

| 图例 | 路径 | 描述 |
| :--- | :--- | :--- |
| **引脚接线指南** | [`images/pinout_guide.png`](./images/pinout_guide.png) | 10-Pin 插座、J2/J3 焊盘与芯片引脚对照 |
| **F1C100s 芯片图** | [`images/f1c100s_chip.png`](./images/f1c100s_chip.png) | QFN-88 封装与周边去耦电容细节 |
| **10-Pin 插座特写** | [`images/crop_conn.png`](./images/crop_conn.png) | 背面 10-Pin 贴片插座走线 |
| **J2 日志串口测试点** | [`images/crop_j2.png`](./images/crop_j2.png) | UART0 TX 测试点焊盘 |
| **J3 USB OTG 焊盘** | [`images/crop_j3.png`](./images/crop_j3.png) | 原生 USB D+/D- 测试点 |
| **U12 背光升压芯片** | [`images/u12_superzoom_enh.png`](./images/u12_superzoom_enh.png) | SOT23-6 升压电路与 PE6 控制走线 |
