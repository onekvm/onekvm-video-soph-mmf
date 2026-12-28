#pragma once

// Internal MMF implementation interface. This is not part of the OneKVM ABI.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include "input_resolution_tracker.hpp"

namespace onekvm { class EncodedPacketPool; }

extern "C" {
struct onekvm_lt6911_input_timing {
    uint32_t csi_width;
    uint32_t csi_height;
    uint32_t hdmi_width;
    uint32_t hdmi_height;
    uint32_t uxc_rx_width;
    uint32_t uxc_rx_height;
    uint32_t uxc_rx_signal;
};

int render_no_signal_nv21(uint8_t *data, int capacity, int width, int height);
int render_no_signal_nv21_for_output(uint8_t *data, int capacity,
                                     int width, int height,
                                     int output_width, int output_height);
int lt6911_get_input_timing(int pipe, struct onekvm_lt6911_input_timing *timing);
int lt6911_get_input_timing_pcie(int pipe, struct onekvm_lt6911_input_timing *timing);
int lt6911_get_input_timing_silent(int pipe, struct onekvm_lt6911_input_timing *timing);
int lt6911_get_input_size(int pipe, uint32_t *width, uint32_t *height);
int lt6911_get_capture_size(uint32_t *width, uint32_t *height);
int lt6911_kick_hdmi(void);
int lt6911_start_csi(void);
int lt6911_start_csi_with_cached_timing(void);
void onekvm_lt6911_i2c_lock(void);
void onekvm_lt6911_i2c_unlock(void);
int onekvm_lt6911_set_active_size(uint32_t width, uint32_t height);
void onekvm_lt6911_get_active_size(uint32_t *width, uint32_t *height);
}

namespace onekvm::mmf {

enum class H26xCodec : uint8_t {
    H265 = 1,
    H264 = 2,
};

constexpr int kDefaultInputFps = 60;
constexpr int kMaxOutputFps = 120;

inline int clamp_output_fps(int fps, int width = 0, int height = 0)
{
	return onekvm::clamp_video_fps(fps, {
		width > 0 ? static_cast<uint32_t>(width) : 0u,
		height > 0 ? static_cast<uint32_t>(height) : 0u});
}

inline int clamp_pipeline_fps(int fps, int in_w, int in_h, int out_w, int out_h)
{
	const int a = clamp_output_fps(fps, in_w, in_h);
	const int b = clamp_output_fps(fps, out_w, out_h);
	return a < b ? a : b;
}

/* VPSS already converts the measured capture rate to the output cadence.
   VENC must not apply that conversion a second time. */
inline int venc_src_fps(int output_fps, int width = 0, int height = 0)
{
	return clamp_output_fps(output_fps, width, height);
}

struct H26xEncoderConfig {
    H26xCodec codec;
    int width;
    int height;
    int pixel_format;
    int gop;
    int input_fps;
    int output_fps;
    int bitrate_kbps;
    /* bitrate_kbps is a hard cap (manual or Core's automatic limit): code
       skipped P pictures while the encoder runs over it. */
    bool frame_skip;
    /* VUI video_full_range_flag; BT.709 colour is always signalled. */
    bool full_range;
    bool adaptive_compression;
};

bool hevc_live_intra_qp_supported();

// Zero allows unlimited consecutive PSKIPs. Count how many refreshes at
// 1 bit per 8 pixels would fit in one second. In the lower tier, reserve
// one share for larger pictures. This never forces an IDR.
inline uint32_t hevc_skip_limit(const H26xEncoderConfig &cfg)
{
	if (!cfg.frame_skip || cfg.codec != H26xCodec::H265 || cfg.bitrate_kbps <= 0 ||
	    cfg.width <= 0 || cfg.height <= 0 || cfg.output_fps <= 0)
		return 0;
	const auto pixels = static_cast<uint64_t>(cfg.width) * cfg.height;
	const auto budget = static_cast<uint64_t>(cfg.bitrate_kbps) * 8000;
	if (budget < 3 * pixels)
		return 0;
	const int refreshes = budget >= 4 * pixels ? 4 : 2;
	return cfg.output_fps > refreshes ? static_cast<uint32_t>((cfg.output_fps - 1) / refreshes) : 1u;
}

struct RateControl {
    int initial_qp;
    int min_qp;
    int max_qp;
};

constexpr int kDefaultIpQpDelta = 2;
constexpr int kConstrainedIpQpDelta = -8;

// NormalP expresses P minus I. Keep separate entry and exit thresholds so
// small changes to the ceiling do not alternate sharp and soft keyframes.
inline int hevc_ip_qp_delta(const H26xEncoderConfig &cfg, const RateControl &rc,
                           int previous)
{
	if (!cfg.adaptive_compression || cfg.codec != H26xCodec::H265 || cfg.width != 1920 || cfg.height != 1080 ||
	    cfg.output_fps != 60 || !cfg.frame_skip || cfg.bitrate_kbps <= 0 ||
	    rc.initial_qp || rc.min_qp || rc.max_qp)
		return kDefaultIpQpDelta;
	if (cfg.bitrate_kbps <= 2000 ||
	    (cfg.bitrate_kbps < 2400 && previous == kConstrainedIpQpDelta))
		return kConstrainedIpQpDelta;
	return kDefaultIpQpDelta;
}

// init sys
/* Reclaim a multimedia generation left by a previous process before touching
   LT6911.  This is intentionally separate from initialize(): the bridge must
   be armed after stale VI teardown but before the new VI starts. */
int reclaim_stale_runtime(void);
/* True once the multimedia kernel interface exists. Never touches LT6911,
   so a caller can poll it while the modules are still loading. */
bool runtime_present(void);
int initialize(void);
int shutdown(void);

// manage vi channels(vi->vpssgroup->vpss->frame)
/* CV181x phy chn 0 is sc_d (max 1920). Always use chn 1 (sc_v1, max
   2880) so 1080p and 1440p share one scaler; HDMI grow/shrink does
   not switch channels. `width` is unused and kept for call sites. */
inline int vpss_phy_channel(int width = 0)
{
	(void)width;
	return 1;
}

/* gop <= 0 selects five seconds of frames at the output rate. An explicit
   interval is left unchanged. Packet loss and new viewers still request an
   IDR immediately. */
inline int default_gop_frames(int fps)
{
	if (fps < 1)
		fps = 1;
	return fps * 5;
}

/* A zero u32BufSize selects the driver's 9 MiB JPEG stream buffer. Size it
   from the picture instead: half a byte per pixel, at least 512 KiB, and no
   larger than the 2 MiB buffer the backend can return. The driver rejects a
   size that is not a multiple of 1024. */
inline uint32_t jpeg_stream_buffer_bytes(int width, int height)
{
	constexpr uint32_t kAlign = 1024;
	constexpr uint32_t kMinimum = 512u * 1024u;
	constexpr uint32_t kMaximum = 2u * 1024u * 1024u;
	uint64_t bytes = 0;
	if (width > 0 && height > 0)
		bytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) / 2u;
	if (bytes < kMinimum)
		bytes = kMinimum;
	if (bytes > kMaximum)
		bytes = kMaximum;
	bytes = (bytes + kAlign - 1u) & ~(static_cast<uint64_t>(kAlign) - 1u);
	return static_cast<uint32_t>(bytes);
}

inline int capture_pool_blocks(int, int)
{
	return 3;
}

inline int vi_common_pool_blocks(int width, int height)
{
	(void)width;
	(void)height;
	/* Producer + VPSS consumer. A third UYVY block sits in VPSS waitq
	   and adds a full frame of capture latency. 2880 already used 2
	   for carveout; 1080p60 CostTime ~6.7 ms is under one period. */
	return 2;
}

int find_free_capture_channel(void);
int start_capture_pipeline(void);
int stop_capture_pipeline(void);
int open_capture_channel(int ch, int width, int height, int format, int fps,
                         int input_fps = kDefaultInputFps);
int close_capture_channel(int ch);
int close_all_capture_channels(void);
int reset_capture_channel(int ch, int width, int height, int format, int fps,
                          int input_fps = kDefaultInputFps);
/* Cached vendor VI statistics only; no procfs dump or hardware probe. */
int capture_input_fps(void);
int update_capture_frame_rate(int ch, int output_fps, int input_fps);
void set_h26x_capture_input_fps(int capture_channel, int input_fps);
// Yield native VI capture before a JPEG/CPU consumer resumes VPSS.
int yield_h26x_vi_direct();
bool h26x_vi_direct_failed(int ch);
bool hevc_vi_direct_supported();
bool capture_channel_open(int ch);
int pause_vpss_channel(int ch);
int resume_vpss_channel(int ch);
int enable_vi_dma(void);
int enable_vi_dma_for_teardown(void);
int pause_vi_dma(void);
int resume_vi_dma(void);
bool vi_dma_running(void);
void park_unbound_vpss_channels();
void set_capture_mirror(int ch, bool en);
void set_capture_flip(int ch, bool en);

// get vi frame
int acquire_capture_frame(int ch, void **data, int *len, int *width, int *height, int *format);
int acquire_capture_frame_timeout(int ch, void **data, int *len, int *width,
	int *height, int *format, int timeout_ms);
// Hardware consumers borrow the VB descriptor without touching CPU pixels.
int acquire_capture_frame_for_encoder_timeout(int ch, int *width,
    int *height, int *format, int timeout_ms);
// Caller has resumed the producer and holds the runtime transaction lease.
int read_capture_frame_for_encoder_timeout(int ch, int *width,
    int *height, int *format, int timeout_ms);
int release_capture_frame(int ch);

// venc
int open_jpeg_encoder(int ch, int w, int h, int format, int quality);
int close_jpeg_encoder(int ch);
int submit_jpeg_frame(int ch, uint8_t *data, int w, int h, int format, int quality);
int submit_jpeg_frame_timeout(int ch, uint8_t *data, int w, int h,
	int format, int quality, int timeout_ms);
int submit_jpeg_capture_frame_timeout(int ch, int capture_ch,
    int quality, int timeout_ms);
int read_jpeg_packet(int ch, uint8_t *dst, int capacity);
int read_jpeg_packet_timeout(int ch, uint8_t *dst, int capacity, int timeout_ms);
int release_jpeg_packet(int ch);
int open_h26x_encoder(int ch, const H26xEncoderConfig &config,
    const RateControl &rate_control);
int close_h26x_encoder(int ch);
int close_all_h26x_encoders();
int submit_h26x_frame(int ch, uint8_t *data, int w, int h, int format);
int read_h26x_packet(int ch, uint8_t *dst, int capacity);
// Copy and release exactly one access unit. H.26x reference frames must remain
// ordered; callers that drain stale units must request an IDR before resuming.
int read_latest_h26x_packet(int ch, uint8_t *dst, int capacity);
int read_latest_h26x_packet_nowait(int ch, uint8_t *dst, int capacity);
// Release every access unit already queued without waiting for a new one.
int drain_h26x_packets(int ch, uint8_t *scratch, int capacity);
int start_h26x_reader(int ch, bool request_idr = true);
void stop_h26x_reader(int ch);
int take_ready_h26x_into(int ch, std::vector<uint8_t> *dst, bool *key_frame,
                         uint64_t *encoded_ns = nullptr);
std::shared_ptr<onekvm::EncodedPacketPool> h26x_packet_pool(int ch);
int read_manual_h26x_frame(int ch, uint8_t *dst, int capacity, int timeout_ms);
int take_ready_h26x_packet(int ch, uint8_t *dst, int capacity,
	bool *key_frame = nullptr);
bool wait_ready_h26x_packet(int ch, int timeout_ms);
uint64_t h26x_reader_last_packet_ns(int ch);
uint64_t h26x_last_encode_ns(int ch);
uint64_t h26x_last_capture_ns(int ch);
uint32_t h26x_last_enc_fps(int ch);
void refresh_h26x_hw_latency(int ch);
void h26x_reader_want_idr(int ch);
/* Drop the userspace queue, including leftover keyframes, and make the reader
   issue RequestIDR even if it is still waiting for StartRecvFrame's first AU. */
void h26x_reader_force_idr(int ch);
int release_h26x_packet(int ch);
int request_h26x_idr(int ch);
int set_h26x_output_fps(int ch, int output_fps, int gop);
int set_h26x_rate_control(int ch, int output_fps, int gop, int bitrate_kbps,
	int initial_qp, int min_qp, int max_qp, bool frame_skip, bool adaptive_compression);
int bind_h26x_to_capture(int ch, int vpss_group, int vpss_channel);
int rebind_h26x_to_vpss(int ch);
bool h26x_bound_to_vi(int ch);
bool h26x_vi_direct_streaming(void);
int park_h26x_capture(int ch);
int begin_idle_h26x_drain(int capture_channel, int *encoder_channel);
int finish_idle_h26x_drain(int encoder_channel);
int unbind_h26x_from_capture(int ch);
int vpss_input_width();
int vpss_input_height();
int capture_use_user_frames();
bool capture_uses_user_frames();
int capture_use_vi_frames();
int submit_vpss_nv21(const uint8_t *nv21, int width, int height,
                    bool content_changed = false);

/* Runtime state for the upper layers, implemented by each runtime (cvi_mpi or
   V4L2). Read under MmfControlLock, like the calls above. */
inline constexpr int kMaxCaptureChannels = 2;
bool runtime_initialized();
bool capture_channel_running(int ch);
bool h26x_encoder_initialized(int ch);
bool h26x_encoder_active();
bool jpeg_encoder_initialized();
int jpeg_capture_channel();
/* Range the opened encoder signals in its VUI: 1 full, 0 limited (also when
   absent, the normative default), -1 unknown. Call before binding. */
int h26x_full_range(int ch);

} // namespace onekvm::mmf
