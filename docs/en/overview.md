# onekvm-video-soph-mmf

English | [简体中文](../zh/overview.md)

NanoKVM video and SRTP crypto backend for OneKVM. It connects the SG2002
multimedia pipeline to the OneKVM backend ABI and keeps vendor MMF code out of
`onekvm-server`.

Device builds go through `onekvm-distro` OpenEmbedded/kas. Do not cross-compile
this tree outside that distro.

The default kernel is **Linux 6.18**.

## Features

- Captures HDMI from the LT6911.
- Hardware-encodes H.264, H.265, and MJPEG.
- Accepts even HDMI timings from 320×200 through 2880×1620, up to 5 MP, within
  a 5 MP at 30 FPS (150M pixel/s) budget. 4K input is unsupported.
- Advertises output profiles through 2880×1620@30. 1920×1080 is up to 90 FPS; 720p
  can follow a 120 Hz HDMI source.
- H.264, scaling, and transforms use VPSS → VENC. A matching driver can
  encode same-size H.265 VI frames directly, through 1920×1080. Core reads
  compressed access units.
- Reports HDMI signal state, sink EDID, capture/encode latency, and a built-in
  no-signal frame for the raw-frame fallback.
- Optional AES-GCM offload through the CVITEK SPACC character device.

The Cube capture path, CSI bridge matching, HDMI watcher, VENC reader, idle
teardown, and snapshot rules are in the Chinese
[video-pipeline.md](../zh/video-pipeline.md).
ABI details are in [abi.md](abi.md).

In synchronous bind mode, VENC poll readiness requires both an encoded frame
and a published `sem_send` token. Poll never consumes that token. The frame
check protects the worker's initial start token; the semaphore check prevents
premature readiness and repeated nonblocking `GetStream` BUSY returns.

The MMF runtime caches H.264/H.265 pack page mappings per channel, bounded to
256 entries and 4 MiB. Packs pin their views from `GetStream` to
`ReleaseStream`; eviction only uses unpinned entries. Oversized or fully pinned
requests use temporary mappings, and successful channel reset/destroy clears
the cache. JPEG keeps temporary mappings. Kernel DMA cache maintenance remains
required before publishing each stream.

The kernel synchronous bind worker reuses a channel-owned `MAX_NUM_PACKS`
descriptor array. Each encoder open file description owns a separate ioctl
scratch array, protected by the existing per-channel ioctl semaphore, including
shared and duplicated file descriptors. `CVI_VENC_GetStreamInto` borrows this
array through the userspace copy; error paths must not free it. Final file
release frees the scratch, and channel destruction joins the worker before
freeing its context. The original `CVI_VENC_GetStream` allocation contract and
userspace ioctl ABI remain unchanged. JPEG scratch is still zeroed.
The read-only load parameters `prealloc_bind_packs` and `prealloc_ioctl_packs`
default to true and allow separate comparisons without changing ownership on a
running channel.

The backend ships as shared libraries:

```text
/usr/lib/onekvm/video-backends/soph-mmf.so    # cvi_mpi runtime, loaded by the default descriptor
/usr/lib/onekvm/video-backends/soph-v4l2.so   # V4L2 runtime without cvi_mpi
```

`onekvm-video-soph-mmf` installs them. OneKVM loads one at runtime; see
[v4l2-backend.md](v4l2-backend.md) for switching. The CMake
project is standalone and does not use MaixCDK.

## Adaptive keyframe compression

This option is off by default in `soph-mmf.so`. Set
`ONEKVM_HEVC_ADAPTIVE_INTRA_QP=1` with a driver reporting
`hevc_live_intra_qp=Y` to enable it for 1080p60 H.265 with default QP settings.
A manual or automatic cap of 2000 kbit/s or less increases keyframe compression.
The normal setting returns at 2400 kbit/s or when the cap is removed.
Small text may look softer for everyone watching the same encoded stream.
See the [video pipeline](../zh/video-pipeline.md) for details.

## Resolution handling

Input detection and stream output are independent. LT6911 input is not a mode
whitelist: even dimensions from 320×200 through 2880×1620 are accepted when
they stay under 5 MP and the 150M pixel/s budget. A 4K timing is recognized
but always reports `out_of_range`.

Selectable output profiles:

```text
2880x1620  2560x1440  1920x1080  1600x900  1440x1080  1440x900
1280x1024  1280x960  1280x800   1280x720
1152x864   1024x768  800x600    640x480
```

The ABI table advertised to Core is the common subset
2880×1620@30, 2560×1440@30, 1920×1080@60, 1280×720@60, 640×480@60.

SG2002 capture always uses VPSS phy channel 1 (`sc_v1`, max width 2880).
Channel 0 (`sc_d`) maxes out at 1920; a 2560-wide 1:1 convert there is tiled
and the NV21 is empty. Auto mode follows an input that can be emitted
directly. Explicit 2880×1620 is the largest native 16:9 profile. Inputs above
2560×1440 use two UYVY VI blocks; the private VPSS pool stays at three blocks,
which fits the NanoKVM 64 MiB video carveout. That profile is capped at 30 FPS
by the pixel budget. 720p can run at 120 FPS when the HDMI source emits
1280×720@120.

## Kernel and drivers

`onekvm-nanokvm` defaults to Linux **6.18**
(`PREFERRED_VERSION_linux-sophgo = "6.18%"`). Recipe `linux-sophgo_6.18.bb`
fetches [`onekvm/linux-6.18-sg200x`](https://github.com/onekvm/linux-6.18-sg200x)
`main` at `70c57e514d79cf98b6bb9122281c5e1986658ecf`. Live devices commonly
report `6.18.45-onekvm-preempt`. A 5.15 recipe still exists for experiments;
it is **not** the default. This repository does not pin a kernel of its own.

Userspace MMF libraries are built from official Sophgo sources, pinned as one
2026-06-30 set. Prebuilt Sipeed MMF blobs are not used.

| Part | Source | Pin |
| --- | --- | --- |
| Linux kernel | [`onekvm/linux-6.18-sg200x`](https://github.com/onekvm/linux-6.18-sg200x) `main` | `70c57e514d79cf98b6bb9122281c5e1986658ecf` (recipe `linux-sophgo` 6.18) |
| Video userspace (`cvi_mpi`) | [`sophgo/cvi_mpi`](https://github.com/sophgo/cvi_mpi) `sg200x-dev` | `75c181ee6e25baca9729a4a9b415f36180b54f93` |
| Sensor list (LT6911) | [`sophgo/SensorSupportList`](https://github.com/sophgo/SensorSupportList) `sg200x-dev` | `f064b02ba8a82746f3e87a2c5bb3bd683ff95db0` |
| `cvi_mpi` build-time osdrv | [`sophgo/osdrv`](https://github.com/sophgo/osdrv) `sg200x-dev` | `aa542c41df94f7bc656cb740f6622a5dca7dc403` |
| Video codec firmware | [`sophgo/ramdisk`](https://github.com/sophgo/ramdisk) | `1ec8fcb63a358c17c369bac38eb42dc16f30a3bb` |
| Video kernel modules | workspace `osdrv-sg200x` (NanoKVM adaptation and Linux 6.18 support maintained in source) | recipe `onekvm-video-soph-mmf-modules` |

Kernel modules include `soph_vcodec.ko`, `soph_jpeg.ko`, `soph_vi.ko`, and
`soph_vpss.ko`. Bind-thread teardown and 6.18 compatibility live in that
module recipe, not in this repository.

Do not mix a different kernel module set, `cvi_mpi`, osdrv, or firmware
revision with this backend. The three application/multimedia IPKs that must
be installed together are:

- `onekvm-video-soph-mmf-runtime` — `cvi_mpi` libraries
- `onekvm-video-soph-mmf-modules` — `soph_*` kernel modules (built for 6.18)
- `onekvm-video-soph-mmf` — this backend `.so`

The kernel image itself is `make kernel`, not `make package mmf`.

## Host-side tests

No SG2002 SDK and no device:

```sh
cmake -S . -B build/host \
  -DONEKVM_BUILD_MMF_BACKEND=OFF \
  -DONEKVM_BUILD_V4L2_BACKEND=OFF \
  -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build/host --parallel
ctest --test-dir build/host --output-on-failure
```

These cover resolution policy, output FPS clamping, VI FPS parsing, H.264
annex B, hardware-latency proc parsing, EDID board probe, snapshot admission,
and no-signal frames.

## Building for the device

From `onekvm-distro`, with machine `onekvm-nanokvm`:

```sh
make package mmf
```

That builds `onekvm-video-soph-mmf-runtime` and `onekvm-video-soph-mmf`.
Equivalent shell:

```sh
./scripts/kas.sh shell kas/nanokvm-sd.yml \
  -c 'bitbake -c package_write_ipk onekvm-video-soph-mmf-runtime onekvm-video-soph-mmf'
```

To compile the current working tree without changing recipe `SRCREV`:

```sh
ONEKVM_DEBUG_WORKTREES=onekvm-video-soph-mmf \
  ./scripts/kas.sh shell kas/nanokvm-sd.yml \
  -c 'bitbake -c package_write_ipk onekvm-video-soph-mmf'
```

See `onekvm-distro/docs/debug-build.md`. Deploy the application IPK only, then
restart `onekvm.service`. Do not change U-Boot, the kernel, or partitions
unless that work is explicitly authorized.

Device-side smoke tests (`tests/bound-reader-stress.cpp`,
`tests/managed-snapshot-smoke.cpp`) are compiled only when `BUILD_TESTING=ON`
and at least one of `ONEKVM_BUILD_MMF_BACKEND` and `ONEKVM_BUILD_V4L2_BACKEND`
is ON. The OE recipe hard-codes
`-DBUILD_TESTING=OFF`; a debug worktree does not change that. Override
`EXTRA_OECMAKE` if you need those binaries.

`tools/lt6911-resolution-probe.c` is not a CMake target. The installed
`.so` hides every symbol except the two query entry points, so the probe
cannot `dlsym` LT6911 helpers from the production library. Use watcher
logs and I2C from a debug build instead.

## OneKVM ABI

The shared library exports exactly two entry points:

- `onekvm_video_backend_query`
- `onekvm_crypto_backend_query`

Interfaces are in `include/onekvm/video_backend_v1.h` and
`include/onekvm/crypto_backend_v1.h`. Both are versioned. Hardware crypto is
not advertised for concurrent H.265 sessions; Core uses software AES-GCM
there. A CryptoDMA `ETIMEDOUT` falls back only for the current batch. Core
automatically probes recovery with exponential backoff capped at 30 seconds;
offload is not permanently disabled for the process lifetime.

## No-signal assets

See [no-signal.md](no-signal.md). After changing the artwork:

```sh
go run ./tools/pack_no_signal.go src/no_signal_frames.inc
```

## License

GNU General Public License v3.0. See [LICENSE](../../LICENSE).
