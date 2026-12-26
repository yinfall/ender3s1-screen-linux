# 06. Marlin 虚拟存储与双仓架构指南

本文档说明 Ender-3 S1 屏幕端（F1C100s Linux）与主板端（STM32F401 Marlin 2.1.3）的整体协作架构、双仓库维护边界、`VS01` 串口协议、一键远程刷写主板固件（MCU OTA）以及配套 Marlin 高速固件构建与校准流程。

---

## 1. 双仓库分工与版本锚定

为保留对上游 Marlin 的 `rebase` / 升级能力，并保持屏幕 Linux 工程轻量独立，项目采用 **双仓库分治 + 屏幕仓做总入口** 的架构：

| 仓库 | 分支 | 基线 | 职责 |
| :--- | :--- | :--- | :--- |
| **`yinfall/ender3s1-screen-linux`**（本仓库） | `marlin-virtual-storage` | `main` (`7947faf`) | U-Boot、Linux 6.6.75 补丁、BusyBox、`apps/virtual-storage`、`apps/marlin`（LVGL + Web）、USB/WiFi 管理、OrcaSlicer 配置与完整文档 |
| **`yinfall/Marlin`** | `codex/marlin-virtual-storage` | 上游 `bugfix-2.1.x` (`2fbad68483`) | `Marlin/src/feature/virtual_storage/` 串口客户端、`buildroot/tests/virtual-storage/build_s1.py` 集成编译脚本、回环单测与 `docs/VirtualStorage.md` |

> **二进制产物管理原则**：`output/zImage`、`output/ender3s1_linux.img(.zip)` 与主板 `s1-f401-integration.bin` 均不纳入 Git 跟踪，按版本统一打包发布到 `ender3s1-screen-linux` 的 GitHub Releases。

---

## 2. 端到端系统架构

```mermaid
graph TB
    subgraph Screen["F1C100s 屏幕 Linux (32 MB RAM)"]
        Init["/init -> /etc/init.d/rcS\n挂载 /boot(FAT32) & /mnt/cache(ext4)"]
        USBM["usbmode\nNCM/Serial/Disk/Host + 12M/480M 速率"]
        WIFIM["wifimgr\nwpa_supplicant + udhcpc + 24s 网关保活"]
        VS["apps/virtual-storage\n独占 /dev/ttyS0 (UART2 250kbaud)"]
        UI["apps/marlin (marlin-ui)\nLVGL 9.2 竖屏 + HTTP/OctoPrint/Moonraker"]
        Cache["/mnt/cache/\nGCODE/ · FIRMWARE/ · *.cfg · plr.state"]
    end

    subgraph MCU["Ender-3 S1 主板 (STM32F401RCT6)"]
        Client["VirtualStorage::Client\nUSART2 PA2/PA3 · 4KB 预读窗"]
        Enc["原厂旋钮编码器\nEXP3 PB15/PB12/PB14"]
        Planner["Marlin 2.1.3 核心\nInput Shaping M593 + Smooth LA + BlockBuf 32"]
        MSD["主板内置 SD 卡\n本地打印 & STM32F4_UPDATE/ OTA"]
    end

    VS <-->|"Unix Seqpacket Socketpair"| UI
    VS <-->|"250000 8N1 · 7E/7D 帧 + CRC16"| Client
    UI --> Cache
    VS --> Cache
    Enc --> Client
    Client --> Planner
    Planner --> MSD
```

### 进程与资源开销（F1C100s 32 MB DDR1 实测）
- **开机可用内存**：总可用 ~21.1 MB，系统稳态剩余 **7–8 MB**（`marlin-ui` 约 2.5 MB、`wpa_supplicant` 1.0 MB、`virtual-storage` < 0.6 MB）。
- **UI 零空闲负载优化**（`apps/marlin/main.c` & `display.c`）：
  1. **LVGL 差量更新**（`ui_set_text` / `ui_set_hidden` 等仅在值变化时更新）；
  2. **局部扫描线刷屏**（`display.c` 仅 `pwrite` 脏区域物理行，避免小刷新搬运整帧 522 KB）；
  3. **`poll()` 事件唤醒 + 旋钮零积压排空**，空闲 CPU 占用从早期的 70% 降至 **0.0%**，系统稳态 `loadavg` ~0.13。
- **流式上传**：Web 服务端接收 G-code / `.bin` 固件使用固定 16 KB 缓冲流式写盘，上传数十 MB 切片内存零增长。

---

## 3. `VS01` 串口协议与打印存储模型

### 3.1 帧格式与精确波特率
- 物理层：UART2（屏幕 `PE7`/`PE8` ↔ 主板 `PA2`/`PA3`，原厂 10-Pin 排线直连），**250,000 bps, 8N1**（屏幕端经 Linux `TCSETS2`/`BOTHER` 配置）。
  - **为什么用 250,000 bps 而非 500,000 bps？** 全志 F1C100s 16550A 串口基频为 `6,250,000 Hz`（仅整数分频）：`500,000` 会取整为分频 `13`（实际 `480,769 bps`，误差 **-3.85%**，采样余量仅 ~13%）；而 `250,000` 恰好整除 `25`（**0.00% 误差**），STM32F401 小数分频 `42M / (16 × 10.5)` 同样 **0.00% 误差**，采样余量扩大近 4 倍。
- 封装：首尾 `0x7E` 定界，`0x7E`/`0x7D` 按 `0x7D + (byte ^ 0x20)` 转义；小端序：`ver(0x01) + op + session(u32) + seq(u32) + offset(u32) + payload(0..512B) + crc16(CCITT 0x1021, init 0xFFFF)`。
- 仅允许 1 个在途请求；客户端维护 4096 B 预读缓存，超时 200 ms 重试（最多 3 次）。
- **停机原因透传（`FaultMsg = 0xE1`）与链路统计**：
  - 主板触发 `Marlin::kill()`（如 `Probing Failed` / `Homing Failed` / `Heating Failed`）时，在 `cli()` 关中断前通过 `card.virtualNotifyKill()` 同步发送 2 遍 `0xE1` 紧急帧；屏幕收到后立即在离线界面红框高亮显示真实报错原因，并永久追加落盘至 `/mnt/cache/marlin_fault.log`。
  - `virtual-storage` 实时统计 UART2 `rx_frames` / `rx_retries` / `rx_crc_err` / `session_resets` 写入 `/tmp/vs_stats`，并通过 Web `GET /api/status` 的 `uart` 与 `fault` 字段实时暴露。

### 3.2 三种打印介质的统一抽象
| 介质 | 实际存储位置 | 文件浏览 | 打印执行路径 |
| :--- | :--- | :--- | :--- |
| **Virtual Storage（默认）** | 屏幕 TF 卡 `/mnt/cache/GCODE/` | 屏幕本地扫描 | `ActStart` / `ActStartAt` → Marlin 经 `VS01` 按 512 B 块流式拉取 |
| **USB 闪存盘** | Host 模式挂载于 `/mnt/usb/` | `usbmode mount-usb` 只读挂载 | 以 `usb/<name>` 路径经 `VS01` 流式供 Marlin 打印 |
| **主板内置 SD 卡** | 主板板载 TF 卡槽 | `ActSdList` 分片遍历 SdFat（DOS 短名 + 长名） | `ActStartLocal` 直接触发 Marlin 原生 SD 打印 |

### 3.3 断电续打（PLR）
- 虚拟存储任务由屏幕端 `marlin-ui` 记录 `/mnt/cache/plr.state`（随 Z 变化或每 5 秒原子落盘 `file / size / pos / z / e / noz / bed / fan / fr / fl / abl / rel_e / rel_xyz`），重启后通过 `ActStartAt`（含精确字节偏移）恢复，不干扰主板原生本地 SD 卡的 PLR 记录。

---

## 4. 一键远程刷写 STM32 主板固件（MCU OTA）

无需拆机插拔主板 TF 卡，即可通过 WiFi 或 USB NCM 一键刷写主板 Marlin 固件（前提：主板 SD 卡槽长期插有一张 FAT32 TF 卡，且主板已运行支持 `ActFlashMcu` 的 `VS01` 固件）。

### 工作原理
1. 客户端通过 `POST /api/firmware/upload`（或直接放入 `/mnt/cache/FIRMWARE/`）上传 `.bin` 固件到屏幕；
2. 屏幕或脚本下发 `ActFlashMcu` (`fw/<name>.bin`)；
3. 主板 Marlin 通过 `VS01` 串口分块读取 `.bin`，以 **短 8.3 文件名** 写入主板 TF 卡 `/STM32F4_UPDATE/` 目录（并自动清理旧 `.bin`），校验写入长度后触发软件复位；
4. Creality STM32F401 Bootloader 自动检测到新的 `.bin` 并在 ~8 秒内完成烧录重启（实测全程 **~12.3 秒**）。

### 命令行一键刷机示例
```bash
# 通过 WiFi 直连刷写主板
python flash_mcu_remote.py --host http://192.168.1.206 \
  ../Marlin/.pio/s1-virtual-storage/s1-f401-integration.bin

# 或通过 USB NCM 直连
python flash_mcu_remote.py --host http://192.168.7.2 \
  ../Marlin/.pio/s1-virtual-storage/s1-f401-integration.bin
```

> ⚠️ **Creality STM32F401 Bootloader 踩坑提示**：
> - Bootloader 对长文件名敏感且会记录上次刷入文件名防重复刷机；手动放卡刷机时务必使用 **全新短 8.3 文件名**（如 `fw01.bin`）放在 `/STM32F4_UPDATE/` 目录，并且**拔掉主板 Type-C 线**防止 USB 反灌供电导致冷启动未触发 Bootloader。

---

## 5. 配套 Marlin 2.1.3 高速固件构建与 EEPROM 校准

### 5.1 构建主板固件
在配套 [`yinfall/Marlin`](https://github.com/yinfall/Marlin)（`codex/marlin-virtual-storage` 分支）根目录运行：

```bash
python buildroot/tests/virtual-storage/build_s1.py
```

脚本会自动校验并拉取上游 Creality Ender-3 S1 STM32F4 示例配置，注入以下实测验证的高速稳定参数，并输出 `.pio/s1-virtual-storage/s1-f401-integration.bin`（RAM ~47.0%，Flash ~77.5%）：
- **通信与编码器**：`VIRTUAL_STORAGE`（USART2 @ 250000 bps，`RX_BUFFER_SIZE 2048`，含 `kill()` 停机原因透传）、`VIRTUAL_STORAGE_ENCODER`（4 脉冲/格），关闭冲突的 Jyers DWIN / LCD 排序。
- **稳定版高速运动栈**（选用正式版 `INPUT_SHAPING_X/Y`，避开实验性 `FT_MOTION` 逐层改频切变 Bug）：
  - `INPUT_SHAPING_X` / `INPUT_SHAPING_Y`（`M593`，默认 `X=45.0 Hz` / `Y=35.0 Hz`，`SHAPING_MIN_FREQ 20.0`，`SHAPING_MAX_STEPRATE 24000`）
  - `SMOOTH_LIN_ADVANCE`（自动启用 `INPUT_SHAPING_E_SYNC`，与整形同步）
  - `BLOCK_BUFFER_SIZE 32`、`BUFSIZE 8`，关闭 `S_CURVE_ACCELERATION`
  - 放开加速度上限：`DEFAULT_MAX_ACCELERATION { 4000, 3000, 200, 5000 }`，`DEFAULT_ACCELERATION 2000`，`DEFAULT_TRAVEL_ACCELERATION 2500`，`DEFAULT_RETRACT_ACCELERATION 1500`，`DEFAULT_EJERK 10.0`
- **保持上游原点对齐**：保留上游 `X_MIN_POS 0`、`Y_MIN_POS 0`，热床有效区偏移统一在 OrcaSlicer 配置中处理（见 [08_OrcaSlicer 配置归档](./08_orcaslicer_profiles_and_maintenance.md)）。

### 5.2 首次刷机后 EEPROM 初始化参考
首次刷入新架构固件后，建议在 Web 终端执行一次恢复默认并写入实机校准值（以下数值为本机实测参考，不同机器请按实测微调 Z-Offset 与 PID）：

```gcode
M502                              ; 加载新固件默认参数（含加速度上限）
M851 X-31.80 Y-40.50 Z-3.10       ; CR-Touch 探针偏移（请务必核实本机 Z 偏移！）
M301 P19.54 I1.69 D54.63          ; 热端 PID
M304 P113.22 I20.55 D415.79       ; 热床 PID
M593 X F45 D0.15                  ; X 轴 ZV 输入整形
M593 Y F35 D0.15                  ; Y 轴 ZV 输入整形
M500                              ; 保存至 EEPROM
```
随后建议在热床 60 °C 状态下运行一次全床调平并保存网格，供“无自动调平”切片配置直接复用：
```gcode
M140 S60
M190 S60
G28
G29 S7200
M500
```

## 屏幕显示、排序与诊断

- 动态文本保留 Montserrat，汉字回退到 14 px、2 bpp 的 Han14 点阵字库。字库随程序只读映射。使用 Pillow 和 Noto Sans SC 可变字体，在 `apps/marlin` 下运行 `python3 gen_cjk.py /path/to/NotoSansSC-VF.ttf` 可重新生成。字库许可见 `han14-OFL.txt`。
- 屏幕存储的网页、OctoPrint 和 Moonraker 上传共用 ext4 扩展属性 `user.marlin.order`。目录保存序号，文件在原子改名前记录自己的序号。序号优先于日期，旧文件按修改时间排序。U 盘按修改时间排序，主板 TF 卡在原有扫描范围内按 FAT 时间排序。列表上限 128 项。
- 启动脚本在 WiFi 连接后后台执行一次 NTP 校时，成功后每 6 小时再试。系统时钟未校准时，网页上传可用浏览器时间设置该文件的修改时间。没有可靠日期的条目显示 `--`。页面日期使用浏览器时区。
- `GET /api/status` 的 `wifi_bars` 为 0 到 4 格，0 表示无可用强度。USB 网络模式 `usb_network` 为 0、1、2，分别表示非 USB 网络、NCM、RNDIS。
- 网页的“通信诊断”读取 `uart`。屏幕计数随串口服务重启清零，主板计数随 MCU 重启清零。最近一次暂停原因不等于完整历史，老主板没有诊断扩展时显示暂无数据。
- 新版主板在 D4 诊断数据后附加 D5 扩展。网页通过 `uart.last_link_fault` 区分会话变更、请求被拒绝、串口发送阻塞和应答超时。`fault_command` 是故障时解析器选中的指令，`fault_file_pos` 是已提交到队列的文件字节偏移，可能领先于实际运动。`fault_tx_sent` 和 `fault_tx_length` 按转义前的帧字节计数，包含帧头和 CRC，不含分隔符。
- `g28_gap_ms`、`g29_gap_ms` 和 `eeprom_gap_ms` 是自开机以来对应阶段观测到的最大通信服务间隔，单位为毫秒。EEPROM 读写可发生在调平期间，这些数值可能重叠，不能据此确定故障发生的具体函数。
