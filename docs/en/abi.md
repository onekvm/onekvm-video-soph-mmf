# OneKVM backend ABI

English | [简体中文](../zh/abi.md)

`soph-mmf.so` exports exactly two symbols. See `src/onekvm_backend.map`:

| Symbol | Header | Role |
|--------|--------|------|
| `onekvm_video_backend_query` | `include/onekvm/video_backend_v1.h` | Capture, encode, EDID, snapshots |
| `onekvm_crypto_backend_query` | `include/onekvm/crypto_backend_v1.h` | Optional SRTP TX AES-GCM |

This is a C ABI. Structures are append-only; callers and the backend both
read `struct_size` first. Vendor MMF symbols stay hidden and never enter
Core's dynamic link set.

`abi_version` is `1` for both tables. An incompatible request fails at
query time so Core can reject the backend during load.

## Video

`driver_id` is `soph-mmf`. Codec mask: `auto`, H.264, H.265, MJPEG.

### Feature bits

| Bit | Meaning |
|-----|---------|
| `SIGNAL_PRESENT` | `source_signal_present` |
| `KEYFRAME` | `encoder_request_keyframe` |
| `BORROWED_PACKET` | `encoder_release_packet` |
| `PREPARE_ENCODE` | `encoder_prepare` (async hand-off on the manual path) |
| `BOUND_ENCODER` | `encoder_bind_source` / `encoder_read_packet` / `encoder_unbind_source` |
| `LATENCY` | `source_latency` / `encoder_latency`, cached samples only |
| `EDID` | `edid_capabilities` / `edid_get` / `edid_set`; no source handle |
| `ENCODER_ALLOCATION` | `encoder_resources` / `encoder_allocate` / `encoder_allocation` |
| `SOURCE_SNAPSHOT` | `source_snapshot` |

`INTERRUPT_READ` is not implemented (`source_interrupt` is `nullptr`).
Status/SSE paths must not `GetFrame`, `GetStream`, or dump procfs.

### Adaptive compression

Only the MMF runtime with live intra-QP support advertises `ADAPTIVE_COMPRESSION_H265`
(bit 22). For `encoder_create` and `encoder_reset`, callers can pass the first
member of `onekvm_video_encoder_options_v1` with `base.struct_size` set to the
size of the whole options structure. Set `adaptive_compression` to 1 to allow
stronger compression under a low bitrate ceiling and 0 to restore the default.
The allocation request still embeds the original 40-byte configuration.

### Advertised formats

The ABI table lists common output profiles. It is not an HDMI input
whitelist:

```text
2880x1620@30  2560x1440@30  1920x1080@60  1280x720@60  640x480@60
```

Pixel format is NV21. Input acceptance and the full selectable list are in
the Chinese [video-pipeline.md](../zh/video-pipeline.md) and
`include/input_resolution_tracker.hpp`.

### Bound vs manual

The KVM live path is **bound**: hardware connects VPSS to VENC, and Core
only calls `encoder_read_packet`. Do not call `source_read` or
`encoder_encode` on that path.

The manual path (`encoder_encode` / `source_read`) is an internal fallback,
for example when another feature also needs a raw frame and may copy one
NV21 buffer. It is not a second public API. Do not `SendFrame` on a live
bound encoder.

### Encoder leases

`encoder_resources` policy is currently one H.26x plus one JPEG.
`hardware_channel_capacity` is the vendor channel count. Callers pick a
policy and input shape, never a hardware channel number.

- `REALTIME`: the KVM live path.
- `BACKGROUND`: does not preempt the realtime encoder. An idle KVM session
  does not mean the encoder is destroyed. Background compositing needs an
  explicit Core ownership hand-off.

`encoder_create` still exists for older callers. New managed paths use
`encoder_allocate`.

### Snapshots

`source_snapshot` reuses the existing VPSS, allocates a JPEG encoder, and
writes the result into the caller's buffer.

- `timeout_ms` max is 1000; 0 means the default 250 ms.
- Explicit width/height must match the current output, or both must be 0.
- Confirmed no-signal / `out_of_range` returns `UNSUPPORTED` and does not
  JPEG-encode the placeholder artwork.
- Callers must not open a second MMF source just to take a snapshot.

### EDID

Library-level; no source handle. After a successful `edid_set`,
`apply_required` tells the host whether to hotplug or reboot. The library
does not `reboot`.

- PCIe: writable + hotplug (`apply_policy=HOTPLUG`).
- Cube / Lite: writable + persistent, `apply_policy=REBOOT`.

## Crypto

`backend_name` is `nanokvm CryptoDMA AES-GCM`. Device node
`/dev/onekvm-crypto-offload`.

Advertised: `AES_GCM_TX`, `AES_GCM_TX_BATCH`.
Do **not** advertise `CONCURRENT_H265_VIDEO`: concurrent H.265 VENC and
CryptoDMA hard-locks the SG2002, so Core uses software AES-GCM for H.265
sessions.

Completion is a poll of `CRYPTODMA_WR_INT`. Do not `wait_event` on PLIC 59
from the live DTB; that interrupt never fires. An ioctl `ETIMEDOUT` falls back
only for the current batch. Core probes recovery after 1, 2, 4, 8, 16, then
30 seconds (capped), avoiding repeated waits on a failing engine without
permanently disabling offload for the process lifetime.

### Encoded stream colour information

`ENCODER_COLOR_INFO` (bit 14) advertises the optional `encoder_color_info` tail.
The sized `onekvm_video_color_info_v1` returns encoded bits per component and
range: unknown (0), limited (1), full (2), explicitly unspecified (3).
MMF configures 8-bit NV21 input. It queries vendor VUI after channel creation and
before bind/StartRecvFrame, then publishes atomic cached metadata. Failed VUI
queries remain unknown. For H.264/H.265, an absent video-signal tag infers
`video_full_range_flag=0` by the codec specification, so the effective range is limited.
Queries do not capture frames, access I2C/proc or wait for VENC. Close/rebuild
clears stale values. Old Core ignores the appended tail; new Core reports unknown
for old backends without inferring values from codec names.

### Stream colour range setting

`soph-mmf.so` declares `SOURCE_COLOR_RANGE` (bit 16) and reads the appended
`color_range` of the source config (Core's `video.color_range`). LT6911 outputs
limited range, so Auto is limited; Full changes only the tag. A new H.264/H.265
channel gets `SetH26xVui` before StartRecvFrame with
`video_signal_type_present_flag=1`, `video_format=5`, `video_full_range_flag`
and BT.709 `1/1/1` colour description; pixels are not converted. A failed write
keeps the stream and `encoder_color_info` reports the value read back. The board
has one HDMI source, so source create/reset publishes the range in a global
atomic that managed allocations read before binding; a range change makes
`encoder_reset` close the channel like a size change, and the next bind rebuilds
it. Source configs are accepted from `ONEKVM_VIDEO_SOURCE_CONFIG_V1_BASE_SIZE`
(old Core: Auto). soph-venc in `soph-v4l2.so` writes no VUI and does not declare
the feature.
