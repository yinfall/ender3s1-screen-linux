# Photo Frame App (`apps/photo-frame`)

面向 **Ender-3 S1 Screen Linux (F1C100s, 480×272 RGB LCD)** 的极简电子相册起步模板，零外部依赖、直接操作 Linux `/dev/fb0` 帧缓冲，静态交叉编译后可执行文件仅 ~450KB。

## 功能特性

- 自动读取 `/dev/fb0` 分辨率与像素格式（兼容 16-bit RGB565 / 24-bit / 32-bit XRGB8888）
- 内置 480×272 全彩测试图（`--demo`），含白边定位框、8 色条与 RGB 平滑渐变
- 原生解码 **24-bit / 32-bit BMP** 与 **PPM (P6)** 图片，等比缩放居中显示（自动黑边填充）
- 支持目录循环幻灯片播放（`--interval <秒>`）

## 编译（WSL / Ubuntu）

```bash
cd apps/photo-frame
make
```

## 快速部署与运行（无需重启或重编内核）

板子开机默认开启 `usbmode net`（IP: `192.168.7.2`），可通过网络秒传到板子运行：

```bash
# 1. 板子串口端开启接收：
nc -l -p 18080 > /tmp/photo-frame && chmod +x /tmp/photo-frame

# 2. PC/WSL 端推送可执行文件：
nc -w 2 192.168.7.2 18080 < photo-frame

# 3. 板子上运行演示画面或播放图片目录：
/tmp/photo-frame --demo
/tmp/photo-frame /mnt/photos --interval 5
```

## 后续扩展方向

- 集成单头文件 `stb_image.h` 支持 **JPEG / PNG** 照片原生解码
- 接入第二分区 Ext4（`/mnt/data/photos`）持久化相册存储 + 内置轻量 HTTP 上传页面（电脑/手机浏览器拖图即显）
- 支持平滑淡入淡出过渡与背光亮度调节（PWM1 / `PE6`）
- 接入板载旋转编码器实现上一张 / 下一张 / 暂停切换
