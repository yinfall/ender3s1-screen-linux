# Creality Ender 3 S1 屏幕主板 (全志 F1C100s) 逆向与移植知识库

本目录记录了对 **Creality 创想三维 Ender 3 S1 3D打印机原厂 4.3 寸显示屏主板（全志 F1C100s SoC，PCB Rev 1.4）** 进行完全逆向工程、串口引出、U-Boot 移植、背光控制、并行 RGB LCD 显示驱动适配、Mainline Linux 6.6 LTS 内核移植与 BusyBox 系统构建的全部技术成果与实战经验。

---

## 目录索引

- [01_硬件逆向与引脚定义 (Hardware Pinout & Schematics)](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/01_hardware_pinout_and_schematics.md)
  - 核心元器件与芯片拓扑
  - 10-Pin 屏幕插座完整引脚定义
  - 板载测试焊盘（J2 串口、J3 USB OTG / FEL 模式）
  - 供电系统架构（DCDC 稳压、背光升压 U12）
  - LCD 屏幕面板规格与 40-Pin FPC 引脚

- [02_U-Boot移植与显存Bug修复 (U-Boot Porting & Framebuffer Fix)](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/02_uboot_porting_and_debugging.md)
  - 全志 F1C100s BROM 启动机制与免拆机安全引导
  - Mainline U-Boot 针对 UART2（PE7/PE8）的底层修改
  - **核心重大 Bug 解决**：全志通用驱动在 32MB 内存上的 4K 显存溢出致命崩溃
  - 4.3 寸 480×272 LCD 并行 RGB 显示参数与背光 PE6 自动配置

- [03_串口交互与常见问题排查 (Serial & Troubleshooting)](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/03_serial_and_peripherals_guide.md)
  - ESP-01 专用 CH340 模块丝印反标陷阱
  - 启动阶段串口异常字符（`$` 滚屏）分析与消除
  - U-Boot 常用控制台与外设调试命令汇总

- [04_SD 卡镜像制作与 Rufus 烧录指南 (SD Card Image & Rufus Guide)](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/04_rufus_sd_card_image_guide.md)
  - 零脚本安全策略与 64MB RAW 镜像结构
  - eGON 引导扇区 (Sector 16) 与 FAT32 (Sector 2048) 架构
  - Rufus 图形化烧录详细步骤与注意事项

- [05_Linux 内核移植与 BusyBox 文件系统指南 (Linux Kernel & Rootfs)](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/05_linux_kernel_porting_and_rootfs.md)
  - Linux 6.6 LTS 内核裁剪与体积优化（ARM926EJ-S @ -Os）
  - 设备树（DTS）内存节点修补与 UART2 串口绑定
  - SimpleFB 显示驱动与时钟门控（CCF）花屏故障攻关
  - 内置 BusyBox Initramfs 制作与秒级启动配置

---

## 硬件逆向参考图例

| 图例 | 路径 | 描述 |
| :--- | :--- | :--- |
| **引脚接线指南** | [pinout_guide.png](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/images/pinout_guide.png) | 10-Pin 插座、J2/J3 焊盘与芯片引脚对照 |
| **F1C100s 芯片图** | [f1c100s_chip.png](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/images/f1c100s_chip.png) | QFN-88 封装与周边去耦电容细节 |
| **10-Pin 插座特写** | [crop_conn.png](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/images/crop_conn.png) | 背面 10-Pin 贴片插座走线 |
| **J2 日志串口测试点** | [crop_j2.png](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/images/crop_j2.png) | UART0 TX 测试点焊盘 |
| **J3 USB OTG 焊盘** | [crop_j3.png](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/images/crop_j3.png) | 原生 USB D+/D- 测试点 |
| **U12 背光升压芯片** | [u12_superzoom_enh.png](file:///D:/AIworkspace/ender3s1_F1C100s_screen/docs/images/u12_superzoom_enh.png) | SOT23-6 升压电路与 PE6 控制走线 |

---

## 项目里程碑达成状态（100% 全部达成）

| 里程碑任务 | 状态 | 详细说明 |
| :--- | :---: | :--- |
| **WSL 交叉编译工具链** | ✅ 完成 | Ubuntu 环境配置 `gcc-arm-linux-gnueabi` (软浮点 ARM926EJ-S) |
| **物理引脚逆向与接线** | ✅ 完成 | 确认 10-pin `DOUT`/`DIN` 走线直通 `PE7`/`PE8`，接通 CH340 串口 |
| **U-Boot SD 卡安全引导** | ✅ 完成 | 利用 BROM 优先加载 SD 卡机制，无需破坏原厂 SPI Flash |
| **U-Boot 串口双向交互** | ✅ 完成 | 移植 UART2 驱动，实现 115200 8N1 命令行双向交互 |
| **LCD 背光控制逆向** | ✅ 完成 | 确认背光使能脚为 `PE6`（原生 PWM1），实现软控点亮与调光 |
| **U-Boot 并行 RGB LCD 显示** | ✅ 完成 | 修复 31.6MB 显存溢出致命 Bug，成功在 480×272 屏幕上点亮 U-Boot 图标 |
| **Linux 6.6 LTS 内核引导** | ✅ 完成 | 修复设备树内存缺失与串口错位，实现 1.8 秒秒级极速开机 |
| **SimpleFB 液晶控制台** | ✅ 完成 | 修复时钟门控花屏 Bug，实现屏幕终端全天候常亮 |
| **BusyBox 交互式 Shell** | ✅ 完成 | 双路控制台（串口 + 屏幕）全功能交互 Shell（支持作业控制、Tab 补全） |
| **打包 Rufus 官方安全烧录镜像** | ✅ 完成 | 产出 `output/ender3s1_linux.img` 标准 64MB 镜像，杜绝误写电脑硬盘 |
