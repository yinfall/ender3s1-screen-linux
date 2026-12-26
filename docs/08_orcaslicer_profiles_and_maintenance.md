# 08. OrcaSlicer 配置归档与日常运维排错手册

本文档记录配套 **OrcaSlicer** 配置文件的使用与原点对齐原理、屏幕 TF 卡无损扩容、无线/有线 OTA 更新屏幕系统，以及实机验证过程中总结的高频排错手册。

---

## 1. OrcaSlicer 配置文件归档（`profiles/orcaslicer/`）

本仓库已归档三份与配套高速 Marlin 2.1.3 固件（`INPUT_SHAPING_X/Y M593` + `SMOOTH_LIN_ADVANCE`）1:1 对齐的实测配置文件：

| 文件 | 用途 | 关键参数 |
| :--- | :--- | :--- |
| [`profiles/orcaslicer/machine/Marlin-Creality Ender-3 S1 0.4 nozzle.json`](../profiles/orcaslicer/machine/Marlin-Creality%20Ender-3%20S1%200.4%20nozzle.json) | 主力机器配置（含区域自适应快速调平） | `gcode_flavor: marlin2`，`host_type: octoprint`，`print_host: 192.168.1.206`，`input_shaping_type: ZV`，起始代码按打印包围盒执行 `G29 S7200 L... R... F... B...`（120 mm/s，限幅 `[20,198]×[20,194]`） |
| [`profiles/orcaslicer/machine/Marlin-Creality Ender-3 S1 0.4 nozzle (No-ABL).json`](../profiles/orcaslicer/machine/Marlin-Creality%20Ender-3%20S1%200.4%20nozzle%20(No-ABL).json) | 免调平快速开打配置 | 相同运动上限，起始代码用 `M420 S1` 直接加载 EEPROM 已保存网床（使用前请确保至少做过一次热态 `G28` + `G29 S7200` + `M500`） |
| [`profiles/orcaslicer/process/Marlin-0.20mm Standard @Creality Ender3S.json`](../profiles/orcaslicer/process/Marlin-0.20mm%20Standard%20@Creality%20Ender3S.json) | 0.20 mm 甜点高速工艺 | 外墙 `90 mm/s @ 1800`，内墙 `140 mm/s @ 2500`，稀疏填充 `160 mm/s @ 2500`，空驶 `250 mm/s @ 3000`，首层 `35 mm/s @ 500` |

### 1.1 热床原点对齐设计（为什么热床区域是 `10x8` 到 `230x228`？）
- 为保持主板 Marlin 固件与上游配置对齐（保留 `X_MIN_POS 0`、`Y_MIN_POS 0`），而 Ender-3 S1 实际喷嘴归零点相对 220×220 有效热床偏左约 10 mm、偏前约 8 mm；
- 因此我们在 OrcaSlicer 机器配置中直接定义 `printable_area: ["10x8", "230x8", "230x228", "10x228"]`，并将起始擦料条移至 `X12.0~14.5, Y28.0~88.0`，彻底避免擦料条掉到热床左侧外面，且换固件不用改坐标。

### 1.2 运动上限（与主板 `build_s1.py` 严格一致）
- **最大速度**：`X 300 / Y 300 / Z 12 / E 50 mm/s`
- **最大加速度**：`X 4000 / Y 3000 / Z 400 / E 5000 mm/s²`
- **CR Touch 双次探测**：5×5 网格。高速模式点间抬升 4 mm（3 + 1），同点复测抬升 2 mm，快探 8 mm/s、慢探 2 mm/s。归零前抬升保留 5 mm。已有 EEPROM 设置的主板需在空闲时应用 `M203 Z12` 和 `M201 Z400`，确认无其他待保存的临时设置后再用 `M500` 持久化。
- **经典 Jerk**：`X 10 / Y 10 / Z 0.3 / E 10 mm/s`
- **压力提前（PA）**：请在**耗材配置**中按实测填写 `M900 K` 值（例如 PETG 约 `0.08`，切勿误写成 `0.8`）。

### 1.3 导入与 OrcaCloud 云同步注意事项
- 若已登录 OrcaSlicer 云同步（`sync_user_preset: true`），**不要在软件运行时直接向用户目录写入全新 JSON**，否则重启后可能被云端覆盖删除；
- 正确姿势：在 OrcaSlicer 界面内基于系统预设点击「另存为」新建配置 → 关闭 OrcaSlicer → 用归档 JSON 覆盖对应文件（并将对应 `.info` 中的 `sync_info` 置为 `update` 并递增 `updated_time`），或直接通过「文件 → 导入 → 导入配置」导入。

---

## 2. 屏幕 TF 卡 `/mnt/cache` 无损扩容

默认 `build_image.sh` 生成的 96 MB 镜像为了便于快速烧录，分区 2（`/mnt/cache`，ext4）初始仅 48 MB（可用约 40 MB）。烧录到 2 GB–32 GB TF 卡后，可按以下任一方式将分区 2 无损扩展至整张卡剩余空间（保留全部 G-code 与配置）：

### 方法 A：在另一台 Linux 主机（或 WSL/读卡器）离线扩容（最简单）
将 TF 卡插入 Linux 主机（假设识别为 `/dev/sdX`，请务必用 `lsblk` 核对设备名！）：
```bash
sudo umount /dev/sdX1 /dev/sdX2 2>/dev/null || true
echo ", +" | sudo sfdisk -N 2 /dev/sdX      # 将分区 2 扩展至卡尾（保留分区 1 BOOT 不动）
sudo partprobe /dev/sdX
sudo e2fsck -f /dev/sdX2                   # 检查文件系统一致性
sudo resize2fs /dev/sdX2                   # 扩展 ext4 文件系统
```

### 方法 B：免拔卡远程扩容（通过 USB `udisk raw`）
1. 将屏幕通过 USB 接入一台 Linux 主机，串口切入 `usbmode udisk raw`（整卡导出为 `/dev/sdX`）；
2. 在宿主机上按方法 A 执行 `sfdisk -N 2` + `e2fsck -f` + `resize2fs`；
3. 完成后执行 `sync` 并切回 `usbmode host`（或 `net`）并重启。

> **关于 `/boot` 分区（46.3 MB FAT32）**：目前 `zImage` + `zImage.bak` 共占 ~12.8 MB，仍有 **~33.5 MB** 余量（足够容纳未来内核体积翻倍，无需改动分区 1）。

---

## 3. 更新屏幕内核 `zImage`（无线 WiFi / USB NCM OTA）

日常迭代屏幕 UI、脚本或内核，**无需拆屏拔 TF 卡**，直接替换 `/boot/zImage` 即可：

1. 在屏幕端（Telnet `192.168.1.206:23` 或 NCM `192.168.7.2:23` / USB 串口）启动接收端口：
   ```sh
   rm -f /boot/zImage.new && (nc -l -p 9999 > /boot/zImage.new && sync) &
   ```
2. 在开发机推送新版 `output/zImage`（WiFi 约 12 秒，NCM 约 3.8 秒）：
   ```sh
   nc 192.168.1.206 9999 < output/zImage
   ```
3. 在屏幕端核对 `md5sum /boot/zImage.new` 与本地完全一致后，原子备份替换并重启：
   ```sh
   cp -f /boot/zImage /boot/zImage.bak && mv -f /boot/zImage.new /boot/zImage && sync && reboot -f
   ```
> 如果新内核无法启动，把 TF 卡插电脑将 `/boot/zImage.bak` 改回 `zImage` 即可 100% 秒回滚。

---

## 4. 常见故障排错速查

| 现象 | 可能原因 | 排查与解决 |
| :--- | :--- | :--- |
| **USB Host 下 WiFi 报 `ep2 RX three-strikes` 或 `vendorreq TimeOut (-110)`** | Host 速率误切到了 `480M (HS)`，或 5V 供电不足 | 确认屏幕 `USB` 菜单 `Host Speed = 12M (FS)`；检查 `cat /sys/module/musb_hdrc/parameters/host_fullspeed` 为 `Y`；检查 USB 口 5V/GND 滤波电容与接地电阻 |
| **连手机热点一直 `CONNECTING`** | 手机热点默认开在 5 GHz | RTL8188CUS 仅支持 **2.4 GHz**，将热点频段切至 2.4 GHz 即可秒连 |
| **Web 页面点「主板 TF 卡」瞬间离线或 MCU OTA 报 `state=8`** | 主板 SD 卡未识别（`flags2` bit0 = 0），或主板仍在跑旧版无 `ActFlashMcu` 固件 | 重新插拔主板 FAT32 TF 卡；若首次刷机请手动将短 8.3 文件名 `.bin` 放入 `/STM32F4_UPDATE/`，**拔掉主板 Type-C 线** 后冷启刷入 |
| **执行 `reboot -f` 后屏幕停在黑屏没起来** | F1C100s 偶发软复位挂起 | 直接关开打印机电源总开关冷启即可 |
| **输入整形振纹测试塔在 Y 轴出现连续斜切** | 使用了实验性 `FT_MOTION` (`M493`) 并逐层改频触发 `prep_for_shaper_change` 相对增量误差 | 本项目配套 `build_s1.py` 已切换为正式版 **`INPUT_SHAPING_X/Y` (`M593`) + `SMOOTH_LIN_ADVANCE`**，彻底无此问题 |
| **OrcaSlicer 点击「移动能力」选项卡自动提示配置被修改** | 机器 JSON 中未固化 `input_shaping_type` | 归档机器配置已显式写入 `"input_shaping_type": "ZV"`，消除自动标脏 |
| **屏幕开机后旋钮无反应但 Web 正常** | 10-Pin 排线松动或主板未启用 `VIRTUAL_STORAGE_ENCODER` | 核对 10-Pin 原厂排线插紧，且主板固件由 `build_s1.py` 编译 |
