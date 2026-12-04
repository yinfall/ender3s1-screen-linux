# Photo Frame App (`apps/photo-frame`)

面向 **Ender-3 S1 Screen Linux (F1C100s, 480×272 RGB LCD, 32MB DDR)** 的嵌入式电子相册，内置三引擎混合解码器与 TF 卡剩余空间自动扩容支持，支持 USB 直连电脑像 U 盘一样拷图即看。

## 功能特性

- **三引擎混合解码（专为 32MB 极小内存优化）**：
  - **JPEG（Baseline）**：集成 `TJpgDec` 流式解码器，支持 1/2、1/4、1/8 IDCT 硬件级降采样，**实机可流畅解码 4000×3000（1200 万像素）手机原图**，内存占用 < 1.5MB，绝不 OOM。
  - **PNG（任意分辨率）**：集成 `pngle` 逐像素流式解码 + 区域均值抗锯齿缩放，**1080P / 4K PNG 仅需 ~2MB 内存**即可无损清晰上屏，并自动混合透明通道。
  - **BMP / GIF / TGA / PPM / 渐进式 JPEG**：由 `stb_image.h` 兜底解码，带分辨率预检防止 OOM。
- **高画质无撕裂渲染**：纯整数双线性插值等比缩放 + 居中黑边填充 + 内存后缓冲一次性 `pwrite` 刷屏。
- **TF 卡剩余空间自动利用（`/mnt/photos`）**：
  - 开机自动执行 `init-photos`，安全地将 TF 卡除 `p1 (/boot)` 与 `p2 (Ext4)` 之外的**全部剩余未分配空间**划分为第 3 分区（FAT32，卷标 **`PHOTOS`**），并支持 UTF-8 中文文件名自动挂载到 `/mnt/photos`。
- **USB 直连拷图即看**：
  - `usbmode udisk` 默认自动暴露大容量的 `PHOTOS` 分区为 Windows 免驱 U 盘（同时保留 USB 串口在线），拷完照片切回 `usbmode net` 自动重挂 `/mnt/photos`。
  - 如需更新系统内核，可使用 `usbmode udisk boot` 暴露 `/boot` 分区。
  - 幻灯片模式会自动监控并重新扫描 `/mnt/photos`，新增照片无需重启即可轮播。

## 硬件旋钮交互（开机自动进入相册轮播）

设备树已将原 10-Pin 串口引脚释放并启用 Port E 硬件中断驱动旋转编码器：
- **编码器 A / B 相** → 10-Pin `DOUT` (`PE7`) / `DIN` (`PE8`)（`/dev/input/event0`，`rotary-encoder`）
- **编码器按下（ENT）** → `J2` 焊盘 (`PE1`)（`/dev/input/event1`，`gpio-keys`）

| 操作 | 功能 |
| :--- | :--- |
| **顺时针旋转** | 立即切换 **下一张照片**（并重置 8 秒轮播计时） |
| **逆时针旋转** | 立即切换 **上一张照片**（如方向相反可加 `--invert`） |
| **短按旋钮** | **暂停 / 恢复** 自动轮播（右上角显示 `\|\|` / `▶` 图标） |
| **长按旋钮（≥ 1.5 秒）** | **一键切换 USB 拷图模式**（屏幕弹出提示并切为 `PHOTOS` 大 U 盘，电脑拷完照片弹出后再次长按即可自动重挂并继续轮播） |

## 日常使用（板子已内置 `/usr/bin/photo-frame`）

```sh
# 1. 切到 U 盘模式（电脑弹出 PHOTOS 大盘，拖入 JPG/PNG/BMP 等照片）
usbmode udisk

# 2. 电脑拷完安全弹出后，在串口切回默认模式（自动重新挂载 /mnt/photos）
usbmode net

# 3. 启动电子相册轮播（默认扫描 /mnt/photos，每 5 秒切换一张）
photo-frame
photo-frame /mnt/photos --interval 8

# 显示单张照片或内置 480x272 校色测试图
photo-frame /mnt/photos/sunset.jpg
photo-frame --demo
```

## 源码编译与单文件快速调试

```bash
# WSL / Ubuntu 交叉编译
cd apps/photo-frame
make
```

```powershell
# Windows 侧一键推送调试（无需重编内核）
python apps/photo-frame/deploy.py --demo
python apps/photo-frame/deploy.py C:\path\to\photo.jpg
```
