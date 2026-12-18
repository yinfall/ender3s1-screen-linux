# 07. USB OTG 双角色、WiFi 与速率调优指南

本文档汇总屏幕板载 USB OTG（J3 焊盘引出）的硬件接线要点、全部 `usbmode` 工作模式、**Host 12 Mbps / Device 480 Mbps 独立速率控制原理**、RTL8188CUS 无线网卡驱动调优与全部内核补丁（`0001`–`0005`）说明。

---

## 1. 硬件改装要点（J3 USB OTG 引出）

F1C100s 的原生 USB OTG 仅在屏幕 PCB 背面预留了 `J3` 测试焊盘（D+ / D-），改装外接 USB 母座时的关键注意事项：

1. **四线定义**：`D+` / `D-` 取自 `J3` 焊盘，尽量短、等长、贴近走线；`GND` 就近接屏幕主板主数字地铺铜（万用表测至 10-Pin 排线 GND 应 `< 0.2 Ω`）；`5V (VBUS)` 取自 10-Pin 排线 5V。
2. **去耦电容**：若接无线网卡，建议紧贴 USB 母座 5V/GND 焊盘并一颗 **220–470 µF（耐压 ≥ 10V）低阻电解电容 + 0.1 µF 瓷片电容** 吸收射频发射脉冲（实测 1000 µF 也可用于 Host 模式，但切回 Device 模式热插拔电脑时浪涌电流偏大）。
3. **4 焊点 Type-C 母座与 CC 引脚陷阱**：
   - 无 CC 检测芯片的 4 焊点 Type-C 母座在 Host 模式下，使用 C-to-C 线直连带 CC/PD 芯片的手机或 Type-C Hub 时无法触发对端开启设备模式（对端检测不到主机侧 Rp 上拉）；
   - 插 **USB-A 无线网卡（RTL8188CUS）** 或免 CC 从设备（如 ESP32-C3 SuperMini）时，直接用 Type-C 公 ↔ USB-A 母 4 线直通转接即可正常工作。

---

## 2. USB OTG 工作模式与独立速率控制

### 2.1 支持的模式（屏幕 `USB` 菜单 / `usbmode` 命令）

| 模式 | `usbmode` 命令 | PID | 功能说明 | 持久化 |
| :--- | :--- | :---: | :--- | :---: |
| **Net + Serial (NCM)** | `usbmode net` | `0x0109` | Win10/11/Linux 免驱原生 CDC NCM 网卡（`192.168.7.2/24` + `udhcpd` + `telnetd`）+ USB 串口 `/dev/ttyGS0` | ✅ |
| **Storage + Serial (BOOT)** | `usbmode udisk boot` | `0x0108` | 导出 FAT32 `/boot` 分区（方便直接替换 `zImage`）+ 保留 `/dev/ttyGS0` | 仅本次 |
| **Storage + Serial (SD)** | `usbmode udisk raw` | `0x0108` | 导出整张 TF 卡 `/dev/mmcblk0`（用于扩容分区或全卡备份，打印中禁止触发）+ `/dev/ttyGS0` | 仅本次 |
| **Serial Only** | `usbmode serial` | `0x0104` | 纯 CDC ACM 串口控制台（`/dev/ttyGS0`） | ✅ |
| **USB Host (WiFi / USB)** | `usbmode host` | — | 主机模式：支持 RTL8188CUS 无线网卡、U 盘（`/mnt/usb`）、CH341/CDC 串口等 | ✅ |
| **RNDIS + Serial** | `usbmode rndis` | `0x0107` | 旧版 Windows 兼容备用模式 | ✅ |

配置文件存储于 `/mnt/cache/`：
- `/mnt/cache/usbmode.cfg`：开机默认模式（`net` / `serial` / `host` / `rndis` / `off`）
- `/mnt/cache/usb_host_speed.cfg`：Host 速率（默认 **`12m`**，可选 `480m`）
- `/mnt/cache/usb_dev_speed.cfg`：Device 速率（默认 **`480m`**，可选 `12m`）

### 2.2 独立速率切换（屏幕菜单 & 命令行）

在屏幕 **`USB`** 菜单最底部（`Back` 上方）提供两个独立开关：
- **`Host Speed`**：默认 **`12M (FS)`**，点击可在 `12M (FS)` ↔ `480M (HS)` 间切换并自动重枚举；
- **`Device Speed`**：默认 **`480M (HS)`**，点击可在 `480M (HS)` ↔ `12M (FS)` 间切换并自动重枚举。

命令行同样支持：
```sh
usbmode status               # 查看当前模式、Host/Device 速率与在线外设
usbmode host-speed 12m       # Host 设为 12 Mbps Full-Speed（推荐 WiFi）
usbmode host-speed 480m      # Host 设为 480 Mbps High-Speed（高速 U 盘测试）
usbmode dev-speed 480m       # Device 设为 480 Mbps High-Speed（默认，NCM ~1.7 MB/s）
usbmode dev-speed 12m        # Device 设为 12 Mbps Full-Speed（劣质线缆/长飞线兜底）
```

---

## 3. 工程复盘：为何 Host 默认锁定 12 Mbps、Device 保持 480 Mbps？

在早期 480 Mbps High-Speed Host 实测中，RTL8188CUS 网卡频繁在启动 16 秒内或大文件上传中途触发：
```text
rtl_usb: reg 0x603/0x608/0x442, usbctrl_vendorreq TimeOut! status:0xffffff92 (-110)
musb-hdrc musb-hdrc.1.auto: ep2 RX three-strikes error
usb 1-1: USB disconnect
```

通过控制变量对比（Device 480M 实测 1.72 MB/s 零掉线、Host 480M 空载扫描 83% 空闲 CPU 仍 16s 掉线、同张网卡插 x86 Z3735F 跑 480M 零丢包、Host 切 12M 后 0 报错连续传 6.68 MB 零掉线），确认根因排序为：
1. **物理链路 480M 信号完整性 + 贴脸 2.4 GHz 射频干扰（主因 ~70%）**：480 Mbps 仅 400 mV 电流差分摆幅（位宽 2.08 ns），自焊飞线/转接头阻抗突变叠加网卡 200 mW（23 dBm）近距射频发射极易打闭眼图引发 CRC 错；而 12 Mbps 为 3.3 V 电压驱动（摆幅大 8 倍、位宽宽 40 倍），几乎免疫。
2. **F1C100s `sunxi-musb` PHY 容错偏弱（次因 ~25%）**：F1C100s 集成 PHY 眼图余量远不如 PC Intel xHCI，且 `musb_host` 遇到连续 3 次错即硬返 `-ESHUTDOWN` 踢断设备；Device 模式下因为由 PC 充当强 Host 兜底且无自焊转接头与射频干扰，所以 480M 能稳定跑出 **1.72 MB/s**。
3. **CPU 算力不是掉线元凶（< 5%）**，但减小 `rtl8192cu` 的 RX 缓冲（`8×15 KB` → `4×4 KB`）显著减轻了无 DMA PIO 模式和 256 KB 一致内存池压力。

### 调优前后实测对比（RTL8188CUS @ `Starfield` 2.4 GHz）

| 指标 | 修复前（Host 480M + 8×15 KB） | 修复后（Host 12M + 4×4 KB） |
| :--- | :---: | :---: |
| USB 底层报错 | 16s 内 `ep2 RX three-strikes` + `-110` 断连 | **0 报错、0 掉线** |
| 路由器 `ping` 延迟 / 丢包 | 46–60 ms / 频发超时 | **6.6–13.3 ms（均 8.9 ms），0% 丢包** |
| Web `/api/status` 响应 | 170–399 ms | **28–61 ms** |
| 1 MB G-code 无线上传 | 中途 USB 掉线（`-ENODEV`） | **1.77 s（578.6 KB/s，HTTP 201）** |
| 6.68 MB `zImage` 无线刷机 | 中途断流 | **12.11 s（538.8 KB/s，MD5 一致）** |

---

## 4. 补丁集总览（`patches/`，完全非重叠）

所有补丁均按顺序独立作用于原始上游源码树，支持重复增量构建与独立 `patch -R` 校验：

| 补丁文件 | 作用目标 | 解决的问题 |
| :--- | :--- | :--- |
| `0001-u-boot-f1c100s-ender3s1-screen.patch` | U-Boot | UART2 串口、480×272 RGB LCD、PE6 背光与 32 MB 内存显存溢出修复 |
| `0002-linux-musb-fix-rx-fifo-flush-regression.patch` | `drivers/usb/musb/musb_gadget.c` | 修复 Linux 6.6.75 `musb_ep_restart` 误冲刷 RX FIFO 导致 Windows Mass Storage 失败的回归 Bug |
| `0003-linux-musb-sunxi-host-mode-and-speed.patch` | `drivers/usb/musb/{musb_core.{h,c},musb_virthub.c,musb_gadget.c,sunxi.c}` | ① 修复 `sunxi-musb` 未绑定 Gadget 时写 `echo host > mode` 被跳过导致 Host 模式失效的内核 Bug；② 新增独立内核参数 `host_fullspeed`（默认 `Y` = 12M）与 `device_fullspeed`（默认 `N` = 480M） |
| `0004-linux-rtl8192cu-default-swenc.patch` | `drivers/net/wireless/realtek/rtlwifi/rtl8192cu/sw.c` | 将 `rtl8192cu` 默认改为软加密（`sw_crypto = 1`），彻底规避硬件 AES 引擎重连/密钥刷新假死 |
| `0005-linux-rtl8192cu-f1c100s-rx-tune.patch` | `drivers/net/wireless/realtek/rtlwifi/rtl8192cu/trx.h` | 将 RX 缓冲从 `8 × 15360 B` 调整为 `4 × 4096 B`（仅占 16 KB 一致内存池），适配 F1C100s PIO 模式 |

---

## 5. WiFi 配网与保活机制（`wifimgr`）

- **支持网卡**：Realtek **RTL8188CUS** (`0bda:8176`，仅 2.4 GHz，固件位于 `firmware/rtlwifi/`，内置静态精简 `wpa_supplicant` 2.10 + `libnl-tiny`）。
- **三种配网方式**：
  1. **Web 控制台**：连接 USB NCM（`http://192.168.7.2/`）或已有 WiFi，在网页 WiFi 页面扫描/输入 SSID 与密码保存；
  2. **命令行**：`wifimgr set "<SSID>" "<PSK>"`（支持带空格 SSID，自动写入 `/mnt/cache/wifi.conf` 并触发重连）；
  3. **SD 卡导入**：在 FAT32 `/boot` 分区放置 `wifi.txt`（内容 `SSID=...` / `PSK=...`），开机自动导入至 `/mnt/cache/wifi.conf`。
- **保活与自愈**：
  - 内核已关闭 `CONFIG_CFG80211_DEFAULT_PS` 防止无线省电休眠导致高延迟；
  - `wifimgr` 启动网卡时自动写入 `power/control=on` 禁用 USB autosuspend；
  - 已连接时每 ~24 秒 `ping` 一次默认网关（防 AP 踢入 inactive），连续 3 次不通或关联后 >16 秒未拿到 DHCP IP 自动复位 `wlan0` 自愈；
  - 错误日志落盘在 `/tmp/wpa.log`（内存盘，正常为 0 字节）。
- **路由器建议**：建议在路由器 DHCP 静态分配中将网卡 MAC 固定为静态 IP（例如 `192.168.1.206`），方便浏览器与 OrcaSlicer 长期直连。

---

## 6. 可选方案：通过局域网 Linux 主机反代 USB NCM

如果不用 USB WiFi 网卡，而是将屏幕以 `Net + Serial (NCM)` 模式有线接入封箱内的另一台 Linux 主机（例如 Klipper/Debian 小主机），可用 Nginx 将屏幕 `192.168.7.2:80` 映射至局域网 `:8080`（注意务必关闭缓冲以支持大切片流式上传）：

```nginx
server {
    listen 8080;
    server_name _;
    client_max_body_size 0;

    location / {
        proxy_pass http://192.168.7.2:80;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_request_buffering off;
        proxy_buffering off;
        gzip off;
        proxy_read_timeout 300s;
        proxy_send_timeout 300s;
    }
}
```
同时在 NetworkManager 中把 NCM 网卡设为 `autoconnect=yes` 且 `ipv4.never-default=yes`（防止 USB 网卡抢占宿主默认网关）。
