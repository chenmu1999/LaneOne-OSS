# LaneOne

[English](README.md)

**面向 Linux 的实时 BC7 / BC1 块压缩跨卡 Vulkan 显示桥。**

LaneOne 可以让无视频输出的计算卡（如 NVIDIA Tesla V100 / P40 / P100）负责 Vulkan 游戏与图形渲染，再借由一块带宽极窄的老亮机卡（哪怕是插在 **PCIe 1.1 x1** 槽上、且**不支持 Vulkan** 的老 OpenGL 显卡），以接近无损的 4:4:4 画质稳定输出 **1080p 60fps**。

---

## 为什么做 LaneOne？

在“无输出计算卡 + 窄 PCIe 通道亮机卡（如 **PCIe 1.1 x1**，有效载荷上限约 180–210 MB/s）”的组合下，传统跨卡显示方案会撞上两堵墙：

1. **裸传帧缓冲带宽爆炸**：1080p@60fps 原始 RGBA8 需要 **497.7 MB/s**，直接顶死 PCIe x1（不足 25 fps）。
2. **老亮机卡不支持 Vulkan**：`primus_vk` 等跨卡层要求双端都支持 Vulkan，老 DX11 / OpenGL 亮机卡无法使用。

LaneOne 利用了几乎所有 DX11+ 显卡硅片里都焊死的固定硬件单元——**TMU（纹理映射单元）**：

| 格式（1920×1080 @ 60fps） | 单帧体积 | 所需带宽 | 画质表现 | 亮机卡解码方式 |
| :--- | :---: | :---: | :--- | :--- |
| 原始 RGBA8 (32 bpp) | 8.29 MB | 497.7 MB/s | 无损 | 无（顶爆 PCIe 1.1 x1） |
| **BC7 Mode 6 (8 bpp, 4:1)** | **2.07 MB** | **124.4 MB/s** | **4:4:4 肉眼近无损** | **TMU 硬件直解 (`BPTC`)** |
| **BC1 (4 bpp, 8:1)** | **1.04 MB** | **62.2 MB/s** | 极速 / 高刷档 | **TMU 硬件直解 (`S3TC`)** |

---

## 架构设计

LaneOne 采用**双进程解耦 + 异步流水线**架构，彻底规避 NVIDIA 与 Mesa `libGL` 在同进程内的符号冲突，并天然兼容 64 位、32 位以及 Steam Pressure Vessel 容器环境：

```text
Vulkan 应用（Steam / DXVK / VKD3D / 模拟器）
  └─ VK_LAYER_LANEONE (liblaneone_vk.so，系统隐式层)
       ├─ 拦截 Xlib/Xcb Surface、Swapchain 与 vkQueuePresentKHR
       ├─ 在渲染卡上用 Vulkan Compute Shader 实时压成 BC7 Mode 6（或 BC1）
       └─ 经 3 槽锁页环形缓冲 -> memfd 共享内存 + eventfd 通知
                                     │
                     Unix Socket (/tmp/laneone-<uid>.sock)
                                     │
                                     ▼
laneone-presenter（宿主机独立 64 位常驻进程，绑定亮机卡 Mesa OpenGL）
  ├─ 在目标应用 X11 窗口上挂载输入穿透子窗口
  ├─ 通过双缓冲 OpenGL PBO 异步 DMA 穿过窄 PCIe 通道
  └─ 全屏三角形 Shader 采样 -> 亮机卡 TMU 硬件直解 BC7 -> VSync 上屏
```

- **默认全局透明零配置**：注册为系统级 **Vulkan 隐式层**（`/etc/vulkan/implicit_layer.d/`），Steam 游戏、PS4/Switch 模拟器点开即用，无需配启动选项或套壳脚本。
- **不误伤桌面与终端**：终端、窗口管理器、OpenGL 界面自然留在亮机卡上运行。
- **闲时零占用**：`laneone-presenter` 只碰亮机卡，不玩游戏时占 **0% CPU、0 MB 计算卡显存**，完全不影响计算卡跑 AI 推理或计算任务。

---

## 快速安装

```bash
git clone https://github.com/chenmu1999/LaneOne-OSS.git
cd LaneOne-OSS

# 仅 64 位
./scripts/install.sh

# 64 位 + 32 位 Vulkan 层（Steam / Proton 推荐）
./scripts/install.sh --with-32
```

卸载：

```bash
./scripts/uninstall.sh
```

---

## 常用环境变量

| 变量 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `DISABLE_LANEONE` | 未设置 | 设为 `1` 可临时绕开 LaneOne（例如 `DISABLE_LANEONE=1 <命令>`）。 |
| `LANEONE_CODEC` | `bc7` | 压缩格式：`bc7`（4:1 高画质）或 `bc1`（8:1 极速低带宽）。 |
| `LANEONE_SOCKET` | `/tmp/laneone-<uid>.sock` | 覆盖 Layer 与 Presenter 之间的 Unix Socket 路径。 |

如需改为显式按需启用，可安装时指定 `./scripts/install.sh --with-32 --mode explicit`，之后用 `laneone-run <命令>` 启动。

---

## 致谢与协议

- 思路参考了 [`felixdoerre/primus_vk`](https://github.com/felixdoerre/primus_vk)、[`richgel999/bc7enc`](https://github.com/richgel999/bc7enc) 与 [`betsey`](https://github.com/darksylinc/betsey)。
- 本项目基于 [MIT + NO CLAUDE（MITNC-1.0）](LICENSE) 开源：对所有人采用 MIT 风格条款，Anthropic, PBC（含 Claude）除外。
