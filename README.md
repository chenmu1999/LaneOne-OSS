# LaneOne

[中文说明](README.zh-CN.md)

**Real-time BC7 / BC1 block-compressed cross-GPU Vulkan display bridge for Linux.**

LaneOne lets a headless compute GPU (such as an NVIDIA Tesla V100 / P40 / P100) render Vulkan applications and output them through a bandwidth-constrained display GPU (even an old OpenGL-only card on a **PCIe 1.1 x1** slot) at **1080p 60fps** with near-lossless 4:4:4 quality.

---

## Why LaneOne?

When pairing a headless datacenter/compute GPU with a cheap display-out card over a narrow PCIe lane (e.g., **PCIe 1.1 x1** with ~180–210 MB/s usable payload), standard cross-GPU solutions hit two hard walls:

1. **Uncompressed framebuffer bandwidth explodes**: 1080p@60fps raw RGBA8 requires **497.7 MB/s**, saturating PCIe x1 below ~25 fps.
2. **Legacy display GPUs lack Vulkan**: Tools like `primus_vk` require Vulkan on both GPUs, which rules out older DX11 / OpenGL-only display cards.

LaneOne solves both by exploiting a fixed-function hardware unit present in every DX11+ GPU — the **TMU (Texture Mapping Unit)**:

| Format (1920×1080 @ 60fps) | Frame Size | Bandwidth | Visual Quality | Display GPU Decode |
| :--- | :---: | :---: | :--- | :--- |
| Raw RGBA8 (32 bpp) | 8.29 MB | 497.7 MB/s | Lossless | None (exceeds PCIe 1.1 x1) |
| **BC7 Mode 6 (8 bpp, 4:1)** | **2.07 MB** | **124.4 MB/s** | **Near-lossless 4:4:4** | **Hardware TMU (`BPTC`)** |
| **BC1 (4 bpp, 8:1)** | **1.04 MB** | **62.2 MB/s** | Fast / high-refresh | **Hardware TMU (`S3TC`)** |

---

## Architecture

LaneOne uses a clean **two-process decoupled design** to avoid NVIDIA/Mesa `libGL` symbol collisions and work seamlessly across 64-bit, 32-bit, and containerized (Steam Pressure Vessel) applications:

```text
Vulkan App (Steam / DXVK / VKD3D / Emulators)
  └─ VK_LAYER_LANEONE (liblaneone_vk.so, implicit Vulkan layer)
       ├─ Intercepts Xlib/Xcb Surface, Swapchain, and vkQueuePresentKHR
       ├─ Runs BC7 Mode 6 (or BC1) Vulkan Compute Shader on Render GPU
       └─ Copies 2.07 MB/frame via 3-slot pinned ring buffer -> memfd + eventfd
                                     │
                     Unix socket (/tmp/laneone-<uid>.sock)
                                     │
                                     ▼
laneone-presenter (standalone 64-bit host daemon on Display GPU / Mesa OpenGL)
  ├─ Attaches click-through X11 child window to the app window
  ├─ Uploads compressed blocks via double-buffered OpenGL PBO async DMA
  └─ Draws a fullscreen triangle -> Display GPU TMU decodes BC7 in hardware -> VSync
```

- **Zero-config by default**: Installed as a system-wide **Vulkan Implicit Layer** (`/etc/vulkan/implicit_layer.d/`), so Vulkan games and emulators automatically use LaneOne without wrapper scripts or launch options.
- **Non-Vulkan apps untouched**: Terminals, window managers, and OpenGL UI stay on the display GPU.
- **Zero idle overhead**: `laneone-presenter` only touches the display GPU (0% CPU, 0 MB render-GPU VRAM when idle), so the compute GPU stays completely free for AI inference or compute workloads.

---

## Requirements

- **Linux (X11)**
- **Render GPU**: Vulkan 1.1+ capable GPU with compute shaders (tested on NVIDIA Tesla V100)
- **Display GPU**: OpenGL 3.3+ GPU with `GL_ARB_texture_compression_bptc` (for BC7) or `GL_EXT_texture_compression_s3tc` (for BC1) and PBO support (tested on AMD Radeon HD 8490 / Mesa `r600g` over PCIe 1.1 x1)
- **Build tools**: `cmake` (>= 3.22), C++20 compiler (`g++` or `clang++`), `glslangValidator` (`glslang-tools`) or `glslc`, `libvulkan-dev`, `libx11-dev`, `libxext-dev`, `libxcb1-dev`, `libgl-dev`
  - For `--with-32` (32-bit Steam/Wine games): `g++-multilib` and `:i386` dev libraries (`libx11-dev:i386`, `libxcb1-dev:i386`)

---

## Quick Start

### Install (System-wide Implicit Layer + User Service)

```bash
git clone https://github.com/chenmu1999/LaneOne-OSS.git
cd LaneOne-OSS

# 64-bit only
./scripts/install.sh

# 64-bit + 32-bit Vulkan layer (recommended for Steam / Proton)
./scripts/install.sh --with-32
```

What `install.sh` does:
1. Builds Release binaries (`build-64` and optionally `build-32`) and runs `ctest` (including 64↔32 cross-ABI IPC tests).
2. Installs `laneone-presenter`, `laneone-run`, and `liblaneone_vk.so` under `/usr/local`.
3. Registers `VK_LAYER_LANEONE` in `/etc/vulkan/implicit_layer.d/` (removing stale explicit manifests).
4. Installs and starts the user service `laneone-presenter.service`, listening on `/tmp/laneone-<uid>.sock`.

After installation, launch any Vulkan app (e.g. `vkcube`, Steam Proton games, emulators) directly — no wrapper needed.

### Uninstall

```bash
./scripts/uninstall.sh
```

---

## Configuration & Environment Variables

| Variable | Default | Description |
| :--- | :--- | :--- |
| `DISABLE_LANEONE` | unset | Set to `1` to bypass `VK_LAYER_LANEONE` for a specific command (`DISABLE_LANEONE=1 <cmd>`). |
| `LANEONE_CODEC` | `bc7` | Compression codec: `bc7` (4:1, 8 bpp, high quality) or `bc1` (8:1, 4 bpp, lower bandwidth). |
| `LANEONE_SOCKET` | `/tmp/laneone-<uid>.sock` | Override the Unix domain socket path shared by layer and presenter. |

### Explicit Layer Mode (Optional)

If you prefer opt-in usage instead of global activation:

```bash
./scripts/install.sh --with-32 --mode explicit
laneone-run --codec bc7 vkcube
```

---

## Benchmarks

Standalone benchmarks are built in `build-64/`:
- `build-64/presenter_bench`: Measures raw PCIe upload throughput & FPS into `laneone-presenter`.
- `build-64/laneone-bench`: Benchmarks V100/Vulkan BC7 Mode 6 & BC1 compute shader encoding time and quality (`--headless --verify`).

---

## Inspiration & Credits

- [`felixdoerre/primus_vk`](https://github.com/felixdoerre/primus_vk) — Vulkan layer WSI/swapchain interception concepts.
- [`richgel999/bc7enc`](https://github.com/richgel999/bc7enc) & [`betsey`](https://github.com/darksylinc/betsey) — Real-time GPU BC7 Mode 6 / BC1 block compression techniques.

## License

[MIT + NO CLAUDE (MITNC-1.0)](LICENSE) — MIT-style terms for everyone except Anthropic, PBC (Claude).
