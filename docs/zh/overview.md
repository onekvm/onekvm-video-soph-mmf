# onekvm-video-soph-mmf

[English](../en/overview.md) | 简体中文

OneKVM 面向 NanoKVM 的视频与 SRTP 加密硬件后端。它把 SG2002 多媒体链路接到
OneKVM Backend ABI，并把厂商 MMF 实现留在独立动态库里，避免 `onekvm-server`
直接依赖 NanoKVM 专用代码。

设备侧构建必须走 `onekvm-distro` 的 OpenEmbedded/kas。禁止树外交叉编译。

当前默认内核是 **Linux 6.18**。

## 主要功能

- 从 LT6911 HDMI 输入采集画面。
- 硬件编码 H.264、H.265 和 MJPEG。
- 接受 320×200 到 2880×1620 范围内、不超过 5 MP 的偶数 HDMI 尺寸，并按
  5 MP@30 FPS（150M pixel/s）吞吐预算判定；不支持 4K 输入。
- 输出档最高 2880×1620@30。1920×1080 最高 90 FPS，720p 可跟随 120 Hz HDMI 源。
- H.264、缩放和变换由 VPSS 交给 VENC；匹配驱动可直接编码同尺寸的 H.265 VI 帧。Core 只读压缩 AU。
- 可以报告 HDMI 信号、sink EDID、采集/编码延迟；原始帧回退路径还能返回内置无信号画面。
- 可通过 CVITEK SPACC 字符设备做可选 AES-GCM 加速。

采集通路、CSIBDG、HDMI watcher、VENC reader、空闲释放与截图约定见
[video-pipeline.md](video-pipeline.md)。ABI 见 [abi.md](abi.md)。

后端以动态库部署：

```text
/usr/lib/onekvm/video-backends/soph-mmf.so    # cvi_mpi 运行时，设备描述符默认加载
/usr/lib/onekvm/video-backends/soph-v4l2.so   # V4L2 运行时，不依赖 cvi_mpi
```

由 `onekvm-video-soph-mmf` 安装，OneKVM 在需要时动态加载。切换方法见
[v4l2-backend.md](v4l2-backend.md)。本项目使用独立
CMake，不依赖 MaixCDK。

## 自适应关键帧压缩

`soph-mmf.so` 默认关闭此选项。设置 `ONEKVM_HEVC_ADAPTIVE_INTRA_QP=1`
并使用报告 `hevc_live_intra_qp=Y` 的驱动后，1080p60 H.265 在使用默认 QP
且手动或自动码率上限降到 2000 kbit/s 及以下时加强关键帧压缩。
上限达到 2400 kbit/s 或取消限制时恢复。共享该通道的所有观看者都可能看到小字变模糊。
详见 [视频流水线](video-pipeline.md)。

## 分辨率处理

HDMI 输入检测与 OneKVM 视频输出相互独立。LT6911 输入不是模式白名单：
在 320×200 到 2880×1620 范围内，偶数尺寸只要不超过 5 MP，并满足 150M pixel/s
预算即可采集。4K 时序仍会被识别，但无论帧率都报告 `out_of_range`。

可选择的输出档：

```text
2880x1620  2560x1440  1920x1080  1600x900  1440x1080  1440x900
1280x1024  1280x960  1280x800   1280x720
1152x864   1024x768  800x600    640x480
```

广告给 Core 的 ABI 表是常用子集：
2880×1620@30、2560×1440@30、1920×1080@60、1280×720@60、640×480@60。

SG2002 采集一律走 VPSS phy 通道 1（`sc_v1`，最大宽 2880）。通道 0（`sc_d`）
最大宽只有 1920，2560 的 1:1 转换会 tile，NV21 全 0。自动模式会跟随可直接输出
的 HDMI 输入。显式 2880×1620 是最大的原生 16:9 输出档；高于 2560×1440 的输入
使用两块 UYVY VI 缓冲，VPSS 私有池仍为三块，可装入 NanoKVM 的 64 MiB 视频
carveout。该档受像素预算限制，最高 30 FPS。HDMI 源为 1280×720@120 时，720p
可以到 120 FPS。

## 内核与驱动

`onekvm-nanokvm` 默认内核是 Linux **6.18**（机型
`PREFERRED_VERSION_linux-sophgo = "6.18%"`）。配方 `linux-sophgo_6.18.bb`
从 [`onekvm/linux-6.18-sg200x`](https://github.com/onekvm/linux-6.18-sg200x)
`main` 检出，`SRCREV` 为 `70c57e514d79cf98b6bb9122281c5e1986658ecf`。
活设备常见 `uname` 为 `6.18.45-onekvm-preempt`。distro 里仍有 5.15 试验配方，
**不是**默认。本仓库不另 pin 内核。

用户态 MMF 库来自 Sophgo 官方源码，锁定在同一批 2026-06-30 版本。不使用
Sipeed SDK 里预编译的 MMF 组件。

| 组件 | 来源 | 锁定版本 |
| --- | --- | --- |
| Linux 内核 | [`onekvm/linux-6.18-sg200x`](https://github.com/onekvm/linux-6.18-sg200x) `main` | `70c57e514d79cf98b6bb9122281c5e1986658ecf`（配方 `linux-sophgo` 6.18） |
| 视频用户态（`cvi_mpi`） | [`sophgo/cvi_mpi`](https://github.com/sophgo/cvi_mpi) `sg200x-dev` | `75c181ee6e25baca9729a4a9b415f36180b54f93` |
| LT6911 传感器列表 | [`sophgo/SensorSupportList`](https://github.com/sophgo/SensorSupportList) `sg200x-dev` | `f064b02ba8a82746f3e87a2c5bb3bd683ff95db0` |
| 编译 `cvi_mpi` 用的 osdrv | [`sophgo/osdrv`](https://github.com/sophgo/osdrv) `sg200x-dev` | `aa542c41df94f7bc656cb740f6622a5dca7dc403` |
| 视频编解码固件 | [`sophgo/ramdisk`](https://github.com/sophgo/ramdisk) | `1ec8fcb63a358c17c369bac38eb42dc16f30a3bb` |
| 视频内核模块 | 工作区 `osdrv-sg200x`（直接维护 NanoKVM 适配与 6.18 API） | 配方 `onekvm-video-soph-mmf-modules` |

OSDRV 模块包括 `soph_vcodec.ko`、`soph_jpeg.ko`、`soph_vi.ko`、`soph_vpss.ko`。
bind 线程回收和 6.18 兼容实现直接维护在 `osdrv-sg200x` 源码仓库。

不要把不同版本的内核模块、`cvi_mpi`、osdrv 或固件和此后端混用。必须一起安装的
三个应用/多媒体 IPK：

- `onekvm-video-soph-mmf-runtime` — `cvi_mpi` 用户态库
- `onekvm-video-soph-mmf-modules` — `soph_*` 内核模块（按 6.18 编）
- `onekvm-video-soph-mmf` — 本后端 `.so`

内核镜像本身走 `make kernel`，不包含在 `make package mmf` 里。

## 主机侧测试

不需要 SG2002 SDK，也不需要设备：

```sh
cmake -S . -B build/host \
  -DONEKVM_BUILD_MMF_BACKEND=OFF \
  -DONEKVM_BUILD_V4L2_BACKEND=OFF \
  -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build/host --parallel
ctest --test-dir build/host --output-on-failure
```

覆盖分辨率策略、输出帧率钳位、VI 帧率解析、H.264 annex B、硬件延迟 proc
解析、EDID 板型、截图准入和无信号画面。

## 为设备构建

在 `onekvm-distro` 中，机型 `onekvm-nanokvm`：

```sh
make package mmf
```

会编 `onekvm-video-soph-mmf-runtime` 和 `onekvm-video-soph-mmf`。等价写法：

```sh
./scripts/kas.sh shell kas/nanokvm-sd.yml \
  -c 'bitbake -c package_write_ipk onekvm-video-soph-mmf-runtime onekvm-video-soph-mmf'
```

用当前工作树编、不改 recipe `SRCREV`：

```sh
ONEKVM_DEBUG_WORKTREES=onekvm-video-soph-mmf \
  ./scripts/kas.sh shell kas/nanokvm-sd.yml \
  -c 'bitbake -c package_write_ipk onekvm-video-soph-mmf'
```

详见 `onekvm-distro/docs/debug-build.md`。只部署应用 IPK，然后重启
`onekvm.service`。未经明确授权不要改 U-Boot、内核或分区。

设备端 smoke（`tests/bound-reader-stress.cpp`、
`tests/managed-snapshot-smoke.cpp`）只有打开 `BUILD_TESTING` 且至少打开
`ONEKVM_BUILD_MMF_BACKEND`、`ONEKVM_BUILD_V4L2_BACKEND` 之一才会编。OE 配方把 `-DBUILD_TESTING=OFF` 写死，debug
worktree 不会改这个开关。需要这两份二进制时再覆盖 `EXTRA_OECMAKE`。

`tools/lt6911-resolution-probe.c` 不是 CMake 目标。量产 `.so` 除两个 query
外全部 hidden，探针对已安装的库 `dlsym` 不到 LT6911 符号。排查用 watcher
日志或调试构建里的 I2C。

## OneKVM ABI

动态库只导出两个入口：

- `onekvm_video_backend_query`
- `onekvm_crypto_backend_query`

接口在 `include/onekvm/video_backend_v1.h` 和
`include/onekvm/crypto_backend_v1.h`，都有明确版本。H.265 会话不广告硬件加密，
Core 改用软件 AES-GCM。CryptoDMA 单次 `ETIMEDOUT` 只让当前批次走软件；
Core 使用最长 30 秒的指数退避自动探测恢复，不会在进程生命周期内永久禁用 offload。

## 无信号画面资源

见 [no-signal.md](no-signal.md)。改图后：

```sh
go run ./tools/pack_no_signal.go src/no_signal_frames.inc
```

## 许可证

GNU General Public License v3.0，完整条款见 [LICENSE](../../LICENSE)。
