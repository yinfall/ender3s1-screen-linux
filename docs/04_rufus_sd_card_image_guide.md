# 04. SD 卡镜像制作与 Rufus 烧录指南 (SD Card Image & Rufus Guide)

## 一、 镜像结构设计原理

全志 F1C100s 的片上 BROM（Boot ROM）在启动时对 MicroSD 卡有严格的扇区规范。为了**彻底规避直接运行底层脚本带来的物理硬盘误写风险**，本项目将整个系统打包为一个标准的 64MB RAW 磁盘镜像：

- 镜像路径：`output/ender3s1_linux.img`（大小刚好 64 MiB）

### 核心内存排布与“零搬移”防踩踏架构：
全志 F1C100s 仅有 32MB SIP DDR1 内存。在 Linux 启动阶段，为了彻底避免内存踩踏，设计了如下无缝对齐方案：
1. **解除 U-Boot 16MB 栈锁定**：将 U-Boot 默认的 16MB 堆栈 `CONFIG_STACK_SIZE` 缩减为工业标准的 256KB，一举释放近 29MB 连续安全内存。
2. **内核零搬移解压**：将 `zImage` 放置在 `0x81000000`（16MB 处）。由于解压目标区（`0x80008000` ~ `0x80AA0000`）完全位于加载点之前，ARM 解压器**无需搬移自身代码**，直接向前平滑解压。
3. **设备树绝对隔离**：将设备树置于 `0x81800000`（24MB 处），与解压区保持 13.4MB 物理安全隔离带，魔数与硬件描述 100% 完好。

### 扇区与镜像架构图：
```
+------------------+ 0 KB (Sector 0)
| MBR 分区表       | 记录主引导分区起始扇区（2048）
+------------------+ 8 KB (Sector 16)
| eGON.BT0 (SPL)   | 全志片上 BROM 加载的最初引导程序
| U-Boot 主程序    | 内置 480x272 并行 RGB 驱动与 PE6 背光软控
+------------------+ 1024 KB / 1 MB (Sector 2048)
|                  |
| FAT32 主分区     | 卷标为 BOOT (大小 63MB)，Windows 可直接识别读写：
| (Partition 1)    |   ├── boot.scr (自动化启动脚本，设好早显控制台)
|                  |   ├── suniv-f1c100s-licheepi-nano.dtb (设备树)
|                  |   └── zImage (Linux 6.6 LTS 内核 + BusyBox 终端)
|                  |
+------------------+ 64 MB (Sector 131071)
```

---

## 二、 使用 Rufus 烧录步骤（100% 硬件安全）

Rufus 是目前 Windows 平台最成熟、对系统固态硬盘保护最严谨的图形化 USB 烧录工具。默认情况下，Rufus 会**彻底隐藏所有本地 NVMe/SATA 硬盘**，只能选择可移动 USB 设备。

### 详细操作指南：
1. **下载或打开 Rufus**（免安装便携版即可）。
2. **设备（Device）**：插入 2G MicroSD 读卡器，确认显示的设备名称为你的 USB 读卡器（例如 `[1.9 GB] Generic STORAGE DEVICE`）。
3. **引导类型选择（Boot selection）**：
   - 点击右侧的 **“选择” (SELECT)** 按钮。
   - 文件过滤器改为 **“所有文件 (*.*)”**。
   - 选中项目目录下的：[output/ender3s1_linux.img](file:///D:/AIworkspace/ender3s1_F1C100s_screen/output/ender3s1_linux.img)。
4. 其余选项（分区类型 MBR、目标系统 BIOS）保持默认。
5. 点击底部 **“开始” (START)**。
6. 弹出的警告对话框确认清除 TF 卡数据，点击 **“确定”**。
7. **3 秒钟内即可烧录完成！**

---

## 三、 烧录后验证
烧录完成后：
1. Windows 资源管理器会自动弹出名为 **`BOOT`** 的可移动磁盘（约 63MB）。
2. 打开该盘，可以看到里面工整存放着：
   - `boot.scr`
   - `suniv-f1c100s-licheepi-nano.dtb`
   - `zImage`
3. 弹出读卡器，插回 Ender 3 S1 屏幕主板插槽，即可插电直接启动！
