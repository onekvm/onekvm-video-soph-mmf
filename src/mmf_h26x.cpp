#include "mmf_internal.hpp"
#include <system_error>
#include "h264_annexb.hpp"
#include "hw_latency_parser.hpp"
#include "packet-buffer-pool.hpp"
#include "vi_direct_policy.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <poll.h>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace onekvm::mmf {

/* Keep enough complete access units to absorb the scheduler stalls caused by
 * synchronous CryptoDMA batches. The Core sender normally drains faster than
 * VENC produces, so this capacity does not add steady-state prefetch latency;
 * it only preserves the P-frame chain across short 50-200 ms stalls. */
constexpr std::size_t kReaderQueueMax = 16;
constexpr std::size_t kReaderPacketCapacity = 1024 * 1024;
constexpr int64_t kVencPollWatchdogUs = 40 * 1000;
constexpr auto kShutdownQuietPeriod = std::chrono::milliseconds(100);
constexpr auto kShutdownDrainLimit = std::chrono::milliseconds(300);

struct H26xQueuedPacket {
	uint64_t encoded_ns = 0;
	std::vector<uint8_t> data;
	bool key_frame = false;
};

struct H26xReader {
	std::thread thread;
	std::atomic<bool> stop{false};
	std::atomic<bool> running{false};
	std::atomic<bool> want_idr{false};
	std::atomic<bool> force_idr{false};
	std::atomic<int> pending_output_fps{0};
	std::atomic<int> pending_gop{0};
	std::atomic<int> pending_bitrate_kbps{0};
	std::atomic<bool> pending_frame_skip{false};
	std::atomic<bool> pending_adaptive_compression{false};
	std::atomic<int> pending_initial_qp{0};
	std::atomic<int> pending_min_qp{0};
	std::atomic<int> pending_max_qp{0};
	std::atomic<uint32_t> pending_rc_mask{0};
	std::atomic<uint64_t> last_packet_ns{0};
	std::atomic<uint64_t> last_drain_ns{0};
	std::atomic<int> read_error{0};
	std::atomic<bool> discard{false};
	std::atomic<int> ready_event_fd{-1};
	std::atomic<int> idle_event_fd{-1};
	std::mutex mu;
	std::mutex join_mu;
	std::condition_variable cv;
	std::deque<H26xQueuedPacket> queue;
	std::shared_ptr<onekvm::EncodedPacketPool> packet_pool;
	// Sole reader owns this VI lease until the corresponding VCL AU has
	// completed and its vendor stream has been released.
	VIDEO_FRAME_INFO_S vi_frame{};
	bool vi_frame_held = false;
	bool vi_submitted = false;
	bool vi_picture_complete = false;
	std::vector<uint8_t> vi_headers;
	std::atomic<int> input_fps{0};
};

static void recycle_reader_buffer(H26xReader &reader, std::vector<uint8_t> &&buf)
{
	if (reader.packet_pool)
		reader.packet_pool->put(std::move(buf));
}

static std::vector<uint8_t> take_reader_buffer(H26xReader &reader)
{
	return reader.packet_pool ? reader.packet_pool->take() : std::vector<uint8_t>{};
}

static void clear_reader_queue(H26xReader &reader)
{
	while (!reader.queue.empty()) {
		recycle_reader_buffer(reader, std::move(reader.queue.front().data));
		reader.queue.pop_front();
	}
}

static H26xReader g_readers[MMF_VENC_MAX_CHN];

static int release_direct_vi_frame(H26xReader &reader)
{
    if (!reader.vi_frame_held) return 0;
    if (reader.vi_submitted && !reader.vi_picture_complete) return -EBUSY;
    const int ret = CVI_VI_ReleaseChnFrame(0, 0, &reader.vi_frame);
    if (ret != CVI_SUCCESS) return ret;
    reader.vi_frame_held = false;
    reader.vi_submitted = false;
    reader.vi_picture_complete = false;
    return 0;
}

/* Give up a VI-direct picture that never produced its VCL AU, so its VI lease
 * can return. The vendor ResetChn refuses a started channel, so stop the manual
 * receiver first; VI-direct has no SYS bind worker that this could strand. */
static int abandon_direct_vi_picture(int ch, H26xEncoderState *info,
                                     H26xReader &reader)
{
    if (!reader.vi_submitted || reader.vi_picture_complete) return CVI_SUCCESS;
    std::fprintf(stderr,
        "OneKVM: VENC %d dropping an unfinished VI-direct picture\n", ch);
    if (info->receiver_started) {
        const CVI_S32 ret = CVI_VENC_StopRecvFrame(ch);
        if (ret != CVI_SUCCESS) return ret;
        info->receiver_started = 0;
    }
    const CVI_S32 ret = CVI_VENC_ResetChn(ch);
    if (ret != CVI_SUCCESS) return ret;
    reader.vi_picture_complete = true;
    reader.vi_headers.clear();
    return CVI_SUCCESS;
}

static void wake_idle_h26x_reader(H26xReader &reader)
{
    const int fd = reader.idle_event_fd.load(std::memory_order_acquire);
    if (fd < 0) return;
    const uint64_t value = 1;
    while (write(fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
}

/* Keep the sole late-AU drain owner, but avoid probing an empty VENC every
 * 40 ms. Resume/stop has a separate wakeup so this idle watchdog does not
 * add latency to a new consumer or native teardown. */
static void wait_idle_h26x_reader(int ch, H26xReader &reader)
{
    const int wake = reader.idle_event_fd.load(std::memory_order_acquire);
    if (wake >= 0) {
        uint64_t value;
        while (read(wake, &value, sizeof(value)) < 0 && errno == EINTR) {}
    }
    if (reader.stop.load(std::memory_order_acquire) ||
        !reader.discard.load(std::memory_order_acquire)) return;
    pollfd fds[2]{};
    fds[0] = {wake, POLLIN, 0};
    fds[1] = {g_runtime.h26x_encoders[ch].fd, POLLIN, 0};
    int result;
    do { result = poll(fds, 2, 500); } while (result < 0 && errno == EINTR);
}

static void notify_h26x_reader(H26xReader &reader)
{
	const int fd = reader.ready_event_fd.load(std::memory_order_acquire);
	if (fd >= 0) {
		const uint64_t value = 1;
		ssize_t written;
		do {
			written = write(fd, &value, sizeof(value));
		} while (written < 0 && errno == EINTR);
		/* EAGAIN only means the event counter is already saturated/readable. */
	}
	if (reader.discard.load(std::memory_order_acquire) || reader.stop.load(std::memory_order_acquire))
		wake_idle_h26x_reader(reader);
	reader.cv.notify_all();
}

static void ensure_h26x_ready_event(H26xReader &reader)
{
    if (reader.idle_event_fd.load(std::memory_order_acquire) < 0) {
        const int idle_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (idle_fd >= 0) reader.idle_event_fd.store(idle_fd, std::memory_order_release);
    }
	if (reader.ready_event_fd.load(std::memory_order_acquire) >= 0)
		return;
	const int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (fd < 0) {
		std::fprintf(stderr,
			"OneKVM: eventfd for VENC reader unavailable: %s; using 1 ms polling\n",
			std::strerror(errno));
		return;
	}
	reader.ready_event_fd.store(fd, std::memory_order_release);
}

static uint64_t reader_now_ns()
{
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count());
}

static void prepare_h26x_reader_shutdown(int ch)
{
	H26xReader &reader = g_readers[ch];
	reader.discard.store(true, std::memory_order_release);
	{
		std::lock_guard<std::mutex> lock(reader.mu);
		clear_reader_queue(reader);
	}
	notify_h26x_reader(reader);
}

static void drain_h26x_reader_for_shutdown(int ch)
{
	H26xReader &reader = g_readers[ch];
	/* DisableChn prevents new VPSS output, but a frame already handed to the
	 * bind worker can still be inside Coda9.  Keep the sole GetStream owner
	 * alive until that tail frame has been copied and released.  Stopping the
	 * bind kthread with a pending encode invokes the driver's safety reset;
	 * Coda9 can then remain busy across the next process' sequence init. */
	const auto deadline = std::chrono::steady_clock::now() + kShutdownDrainLimit;
	auto quiet_since = std::chrono::steady_clock::now();
	uint64_t observed = reader.last_drain_ns.load(std::memory_order_acquire);
	std::unique_lock<std::mutex> lock(reader.mu);
	for (;;) {
		const auto now = std::chrono::steady_clock::now();
		const uint64_t drained = reader.last_drain_ns.load(std::memory_order_acquire);
		if (drained != observed) {
			observed = drained;
			quiet_since = now;
		}
		if (now - quiet_since >= kShutdownQuietPeriod || now >= deadline)
			break;
		const auto quiet_deadline = quiet_since + kShutdownQuietPeriod;
		reader.cv.wait_until(lock,
			quiet_deadline < deadline ? quiet_deadline : deadline);
	}
}
static int _validate_venc_cfg(int ch, const H26xEncoderConfig *cfg)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || cfg == NULL) {
		printf("Invalid venc channel or config, ch:%d\r\n", ch);
		return -1;
	}
	if (g_runtime.reference_count == 0)
		return -1;
	/* Let the ABI allocator distinguish an occupied hardware channel from an
	 * invalid encoder configuration and continue with the next channel. */
	if (g_runtime.h26x_encoders[ch].initialized)
		return -EBUSY;
	/* Keep the current protective single-H.26x policy. Prior dual-channel
	 * experiments hit vendor-driver lockups; other codec/channel combinations
	 * have not been validated. JPEG uses its separate path alongside H.26x. */
	if (g_runtime.h26x_encoder_active)
		return -ENOSPC;
	if (cfg->codec != H26xCodec::H265 && cfg->codec != H26xCodec::H264) {
		printf("Unsupported venc codec type:%d\r\n", static_cast<int>(cfg->codec));
		return -1;
	}
	if (cfg->width <= 0 || cfg->height <= 0 || (cfg->width & 1) || (cfg->height & 1) ||
		cfg->gop <= 0 || cfg->input_fps <= 0 || cfg->output_fps <= 0 ||
		cfg->output_fps > cfg->input_fps || cfg->bitrate_kbps <= 0) {
		printf("Invalid venc config: %dx%d, gop:%d, fps:%d/%d, bitrate:%d\r\n",
			cfg->width, cfg->height, cfg->gop, cfg->input_fps, cfg->output_fps, cfg->bitrate_kbps);
		return -1;
	}
	return 0;
}

static void _set_venc_common_attr(VENC_CHN_ATTR_S *attr, const H26xEncoderConfig *cfg)
{
	memset(attr, 0, sizeof(*attr));
	attr->stVencAttr.enType = cfg->codec == H26xCodec::H265 ? PT_H265 : PT_H264;
	attr->stVencAttr.u32MaxPicWidth = cfg->width;
	attr->stVencAttr.u32MaxPicHeight = cfg->height;
	attr->stVencAttr.u32BufSize = MMF_VENC_STREAM_BUF_SIZE;
	attr->stVencAttr.bByFrame = CVI_TRUE;
	attr->stVencAttr.u32PicWidth = cfg->width;
	attr->stVencAttr.u32PicHeight = cfg->height;
	if (cfg->codec == H26xCodec::H264)
		attr->stVencAttr.u32Profile = H264E_PROFILE_BASELINE;
	attr->stVencAttr.bEsBufQueueEn = CVI_TRUE;
	/* Isolate SendFrame/GetStream only when userspace pairs them. The bound
	   VPSS→VENC path never calls SendFrame; leaving this on encodes frames
	   (EncodedFrame++) but never queues them for GetStream (LeftFrm=0). */
	attr->stVencAttr.bIsoSendFrmEn = CVI_FALSE;
	attr->stGopAttr.enGopMode = VENC_GOPMODE_NORMALP;
	attr->stGopAttr.stNormalP.s32IPQpDelta = kDefaultIpQpDelta;
}

static void _set_h264_vbr_attr(VENC_CHN_ATTR_S *attr, const H26xEncoderConfig *cfg)
{
	/* Coda H.264 AVBR never updates MotionLv on NanoKVM PCIe, so
	 * still-QP stays clamped and live MaxBitRate changes never retarget RC.
	 * VBR applies Max × ChangePos from the next picture (soph_vc_driver
	 * since osdrv 495d985; before, from the next GOP start). */
	attr->stRcAttr.enRcMode = VENC_RC_MODE_H264VBR;
	attr->stRcAttr.stH264Vbr.u32Gop = cfg->gop;
	attr->stRcAttr.stH264Vbr.u32StatTime = MMF_VENC_AVBR_STAT_TIME;
	attr->stRcAttr.stH264Vbr.u32SrcFrameRate = cfg->input_fps;
	attr->stRcAttr.stH264Vbr.fr32DstFrameRate = cfg->output_fps;
	attr->stRcAttr.stH264Vbr.u32MaxBitRate = cfg->bitrate_kbps;
	attr->stRcAttr.stH264Vbr.bVariFpsEn = CVI_FALSE;
}

static void _set_h265_avbr_attr(VENC_CHN_ATTR_S *attr, const H26xEncoderConfig *cfg)
{
	attr->stRcAttr.enRcMode = VENC_RC_MODE_H265AVBR;
	attr->stRcAttr.stH265AVbr.u32Gop = cfg->gop;
	attr->stRcAttr.stH265AVbr.u32StatTime = MMF_VENC_AVBR_STAT_TIME;
	attr->stRcAttr.stH265AVbr.u32SrcFrameRate = cfg->input_fps;
	attr->stRcAttr.stH265AVbr.fr32DstFrameRate = cfg->output_fps;
	attr->stRcAttr.stH265AVbr.u32MaxBitRate = cfg->bitrate_kbps;
	attr->stRcAttr.stH265AVbr.bVariFpsEn = CVI_FALSE;
}

static CVI_U32 _max_i_qp(CVI_U32 min_qp, CVI_U32 max_qp)
{
	/* kmpp rc:qp_max_i is 2 below rc:qp_max. */
	CVI_U32 i_max = max_qp >= 2 ? max_qp - 2 : max_qp;
	if (i_max < min_qp)
		i_max = min_qp;
	return i_max;
}

template <typename VbrParam>
static void _set_vbr_rc_limits(VbrParam *p, CVI_U32 min_qp, CVI_U32 max_qp)
{
	p->s32ChangePos = 90;
	p->u32MinIprop = 1;
	p->u32MaxIprop = 100;
	p->s32MaxReEncodeTimes = 0;
	p->u32MaxQp = max_qp;
	p->u32MinQp = min_qp;
	p->u32MaxIQp = _max_i_qp(min_qp, max_qp);
	p->u32MinIQp = min_qp;
}

template <typename AvbrParam>
static void _set_avbr_rc_limits(AvbrParam *p, CVI_U32 min_qp, CVI_U32 max_qp)
{
	p->s32ChangePos = 90;
	p->u32MinIprop = 1;
	p->u32MaxIprop = 100;
	p->s32MaxReEncodeTimes = 0;
	p->u32MaxQp = max_qp;
	p->u32MinQp = min_qp;
	p->u32MaxIQp = _max_i_qp(min_qp, max_qp);
	p->u32MinIQp = min_qp;
	p->s32MinStillPercent = MMF_VENC_AVBR_MIN_STILL_PERCENT;
	/* CreateChn default is 1 (near-lossless). That pins still bitrate
	 * independent of MaxBitRate. Use the notes still cap [32, 40] so
	 * a low UI ceiling can raise QP; 32 blocked the slider. */
	CVI_U32 still_qp = MMF_VENC_AVBR_MAX_STILL_QP;
	if (still_qp < min_qp)
		still_qp = min_qp;
	if (still_qp > p->u32MaxIQp)
		still_qp = p->u32MaxIQp;
	p->u32MaxStillQP = still_qp;
	p->u32MotionSensitivity = MMF_VENC_AVBR_MOTION_SENSITIVITY;
	p->s32AvbrFrmLostOpen = 0;
	p->s32AvbrFrmGap = 0;
	p->s32AvbrPureStillThr = 4;
}

static CVI_S32 _set_venc_rc_param(int ch, const H26xEncoderConfig *cfg,
	const RateControl *rc)
{
	CVI_S32 ret;
	VENC_RC_PARAM_S param;
	const CVI_U32 min_qp = rc != NULL && rc->min_qp > 0
		? (CVI_U32)rc->min_qp : MMF_VENC_DEFAULT_MIN_QP;
	const CVI_U32 max_qp = rc != NULL && rc->max_qp > 0
		? (CVI_U32)rc->max_qp : MMF_VENC_DEFAULT_MAX_QP;
	const CVI_U32 initial_qp = rc != NULL && rc->initial_qp > 0
		? (CVI_U32)rc->initial_qp : MMF_VENC_DEFAULT_INITIAL_QP;
	if (min_qp > max_qp) {
		printf("Invalid effective VENC QP range: %u-%u\n", min_qp, max_qp);
		return CVI_FAILURE;
	}
	ret = CVI_VENC_GetRcParam(ch, &param);
	if (ret != CVI_SUCCESS) {
		printf("CVI_VENC_GetRcParam failed with %d\n", ret);
		return ret;
	}

	/* Default QP matches kmpp. Image-quality presets only change bitrate. */
	param.s32FirstFrameStartQp = initial_qp;
	param.s32InitialDelay = 1000;
	if (cfg->codec == H26xCodec::H265)
		_set_avbr_rc_limits(&param.stParamH265AVbr, min_qp, max_qp);
	else
		_set_vbr_rc_limits(&param.stParamH264Vbr, min_qp, max_qp);

	ret = CVI_VENC_SetRcParam(ch, &param);
	if (ret != CVI_SUCCESS)
		printf("CVI_VENC_SetRcParam failed with %d\n", ret);
	return ret;
}

static CVI_S32 _set_h264_entropy(int ch)
{
	VENC_H264_ENTROPY_S entropy;
	memset(&entropy, 0, sizeof(entropy));
	entropy.u32EntropyEncModeI = H264E_ENTROPY_CAVLC;
	entropy.u32EntropyEncModeP = H264E_ENTROPY_CAVLC;
	entropy.u32EntropyEncModeB = H264E_ENTROPY_CAVLC;
	CVI_S32 ret = CVI_VENC_SetH264Entropy(ch, &entropy);
	if (ret != CVI_SUCCESS)
		printf("CVI_VENC_SetH264Entropy failed with %d\n", ret);
	return ret;
}

/* Under a hard cap the vendor RC codes skipped P pictures while its leaky
 * bucket (bits over the per-frame target) exceeds 1.1 s (H.264) / 1.2 s
 * (H.265) of the cap: the vendor default thresholds. */
static CVI_S32 _set_venc_frame_lost(int ch, const H26xEncoderConfig *cfg)
{
	VENC_FRAMELOST_S fl{};
	const CVI_U32 per_kbps = cfg->codec == H26xCodec::H265 ? 1200 : 1100;

	fl.bFrmLostOpen = cfg->frame_skip ? CVI_TRUE : CVI_FALSE;
	fl.enFrmLostMode = FRMLOST_PSKIP;
	fl.u32EncFrmGaps = hevc_skip_limit(*cfg);
	fl.u32FrmLostBpsThr = std::max<CVI_U32>(
		64000, static_cast<CVI_U32>(cfg->bitrate_kbps) * per_kbps);
	const CVI_S32 ret = CVI_VENC_SetFrameLostStrategy(ch, &fl);
	if (ret != CVI_SUCCESS)
		printf("CVI_VENC_SetFrameLostStrategy [%d] failed with %#x\n", ch, ret);
	return ret;
}

/* Signal BT.709 and the source's range; pixels are not converted. Without
 * a video-signal tag decoders infer limited range and guess the matrix. */
static CVI_S32 _set_h26x_vui(int ch, const H26xEncoderConfig *cfg)
{
	auto fill = [cfg](VENC_VUI_VIDEO_SIGNAL_S *signal) {
		signal->video_signal_type_present_flag = 1;
		signal->video_format = 5; /* unspecified */
		signal->video_full_range_flag = cfg->full_range ? 1 : 0;
		signal->colour_description_present_flag = 1;
		signal->colour_primaries = 1; /* BT.709 */
		signal->transfer_characteristics = 1;
		signal->matrix_coefficients = 1;
	};
	CVI_S32 ret;
	if (cfg->codec == H26xCodec::H265) {
		VENC_H265_VUI_S vui{};
		ret = CVI_VENC_GetH265Vui(ch, &vui);
		if (ret == CVI_SUCCESS) {
			fill(&vui.stVuiVideoSignal);
			ret = CVI_VENC_SetH265Vui(ch, &vui);
		}
	} else {
		VENC_H264_VUI_S vui{};
		ret = CVI_VENC_GetH264Vui(ch, &vui);
		if (ret == CVI_SUCCESS) {
			fill(&vui.stVuiVideoSignal);
			ret = CVI_VENC_SetH264Vui(ch, &vui);
		}
	}
	if (ret != CVI_SUCCESS)
		printf("CVI_VENC_SetH26xVui [%d] failed with %#x\n", ch, ret);
	return ret;
}

bool hevc_live_intra_qp_supported()
{
	// Older drivers ignore live GOP attributes. Never change the starting
	// delta unless a later bitrate update can also undo it.
	FILE *cap = std::fopen("/sys/module/soph_vc_driver/parameters/hevc_live_intra_qp", "r");
	if (!cap)
		return false;
	const int value = std::fgetc(cap);
	std::fclose(cap);
	return value == 'Y';
}

static int create_h26x_channel(int ch, const H26xEncoderConfig &config,
	const RateControl &rate_control)
{
	const H26xEncoderConfig *cfg = &config;
	const RateControl *rc = &rate_control;
	const int validation = _validate_venc_cfg(ch, cfg);
	if (validation != 0)
		return validation;
	if (rc->initial_qp < 0 || rc->initial_qp > 51 ||
		rc->min_qp < 0 || rc->min_qp > 51 ||
		rc->max_qp < 0 || rc->max_qp > 51 ||
		(rc->min_qp > 0 && rc->max_qp > 0 && rc->min_qp > rc->max_qp)) {
		printf("Invalid custom VENC RC config\n");
		return -1;
	}

	VENC_CHN_ATTR_S attr;
	H26xEncoderState *info = (H26xEncoderState *)&g_runtime.h26x_encoders[ch];
	_set_venc_common_attr(&attr, cfg);
	if (cfg->codec == H26xCodec::H265)
		_set_h265_avbr_attr(&attr, cfg);
	else
		_set_h264_vbr_attr(&attr, cfg);

	if (cfg->codec == H26xCodec::H265 && cfg->adaptive_compression)
		attr.stGopAttr.stNormalP.s32IPQpDelta = hevc_ip_qp_delta(config, *rc, kDefaultIpQpDelta);

	CVI_S32 ret = CVI_VENC_CreateChn(ch, &attr);
	if (ret != CVI_SUCCESS) {
		printf("CVI_VENC_CreateChn [%d] failed with %d\n", ch, ret);
		return ret;
	}
	if ((ret = _set_venc_rc_param(ch, cfg, rc)) != CVI_SUCCESS)
		goto fail_channel;
	(void)_set_venc_frame_lost(ch, cfg);
	if (cfg->codec == H26xCodec::H264 &&
		(ret = _set_h264_entropy(ch)) != CVI_SUCCESS)
		goto fail_channel;
	/* A failed VUI write keeps the stream; encoder_color_info reads back
	   what the channel actually signals. */
	(void)_set_h26x_vui(ch, cfg);

	memset(info, 0, sizeof(*info));
	info->fd = -1;
	info->ch = ch;
	info->codec = cfg->codec;
	info->staging_pool_id = (uint32_t)-1;
	info->staging_frame = NULL;
	info->stream.pstPack = info->packs;
	memcpy(&info->cfg, cfg, sizeof(*cfg));
	info->rate_control = *rc;
	info->initialized = 1;
	info->receiver_started = 0;
	g_runtime.h26x_encoder_active = 1;
	return CVI_SUCCESS;

fail_channel:
	CVI_VENC_DestroyChn(ch);
	return ret;
}

int open_h26x_encoder(int ch, const H26xEncoderConfig &config,
	const RateControl &rate_control)
{
	return create_h26x_channel(ch, config, rate_control);
}

int close_h26x_encoder(int ch) {
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return -1;
	if (!g_runtime.h26x_encoders[ch].initialized) {
		stop_h26x_reader(ch);
		return 0;
	}
	H26xEncoderState *info = &g_runtime.h26x_encoders[ch];
	const bool was_bound_to_capture = info->bound_to_capture;
    if (info->bound_to_vi) stop_h26x_reader(ch);
	if (info->stream_held)
		release_h26x_packet(ch);
	if (was_bound_to_capture && !info->bound_to_vi) {
		/* An idle stream can arrive here with VPSS parked.  Feed and drain one
		 * final frame so a reader already inside the vendor GetStream path can
		 * leave the codec lock, then stop new input and wait out the tail frame. */
		if (resume_vi_dma() != 0 ||
		    resume_vpss_channel(info->capture_channel) != 0) {
			std::fprintf(stderr,
				"OneKVM: failed to resume VENC %d producer for shutdown\n", ch);
		}
		prepare_h26x_reader_shutdown(ch);
		if (pause_vpss_channel(info->capture_channel) == 0)
			drain_h26x_reader_for_shutdown(ch);
		else
			std::fprintf(stderr,
				"OneKVM: failed to pause VENC %d producer for shutdown\n", ch);
	}
	stop_h26x_reader(ch);

    CVI_S32 s32Ret = CVI_SUCCESS;
    if (info->bound_to_vi) {
        s32Ret = abandon_direct_vi_picture(ch, info, g_readers[ch]);
        if (s32Ret != CVI_SUCCESS) {
            std::fprintf(stderr,
                "OneKVM: closing VENC channel %d failed to drop the VI-direct picture %#x\n",
                ch, s32Ret);
            return s32Ret;
        }
    }
    if (info->bound_to_vi && release_direct_vi_frame(g_readers[ch]) != 0)
        return -EBUSY;
    g_readers[ch].vi_headers.clear();
	if (info->bound_to_capture)
		unbind_h26x_from_capture(ch);
	/* Stop only after SYS unbind has made enable_bind_mode false.  At this point
	 * the reader has drained the paused producer, so kthread_stop joins an idle
	 * bind worker instead of cancelling a live Coda9 command. */
	if (info->receiver_started) {
		std::fprintf(stderr,
			"OneKVM: closing VENC channel %d stage=quiesced-worker-stop\n", ch);
		s32Ret = CVI_VENC_StopRecvFrame(ch);
		if (s32Ret != CVI_SUCCESS)
			printf("CVI_VENC_StopRecvPic failed with %d\n", s32Ret);
		else
			info->receiver_started = 0;
	}

	std::fprintf(stderr,
		"OneKVM: closing VENC channel %d stage=reset-destroy\n", ch);
	s32Ret = CVI_VENC_ResetChn(ch);
	if (s32Ret != CVI_SUCCESS) {
		printf("CVI_VENC_ResetChn vechn[%d] failed with %#x!\n", ch, s32Ret);
	}

	s32Ret = CVI_VENC_DestroyChn(ch);
	if (s32Ret != CVI_SUCCESS) {
		printf("CVI_VENC_DestroyChn [%d] failed with %d\n", ch, s32Ret);
	}

	if (g_runtime.h26x_encoders[ch].staging_frame) {
		free_frame(g_runtime.h26x_encoders[ch].staging_frame);
		g_runtime.h26x_encoders[ch].staging_frame = NULL;
	}
	if (g_runtime.h26x_encoders[ch].staging_pool_id != (uint32_t)-1) {
		_destroy_vb_pool(g_runtime.h26x_encoders[ch].staging_pool_id);
		g_runtime.h26x_encoders[ch].staging_pool_id = (uint32_t)-1;
	}

	if (g_runtime.h26x_encoders[ch].codec == H26xCodec::H264 ||
		g_runtime.h26x_encoders[ch].codec == H26xCodec::H265) {
		g_runtime.h26x_encoder_active = 0;
	}
	g_runtime.h26x_encoders[ch].initialized = 0;
	g_runtime.h26x_encoders[ch].fd = -1;

	return 0;
}

int close_all_h26x_encoders() {
	for (int i = 0; i < MMF_VENC_MAX_CHN; i ++) {
		close_h26x_encoder(i);
	}
	return 0;
}

VIDEO_FRAME_INFO_S *find_capture_frame(uint8_t *data, int w, int h, int format)
{
	for (int vi_ch = 0; vi_ch < MMF_VI_MAX_CHN; ++vi_ch) {
		VIDEO_FRAME_INFO_S *frame = &g_runtime.vi_frame[vi_ch];
		if (!g_runtime.vi_chn_is_inited[vi_ch] || frame->stVFrame.pu8VirAddr[0] != data)
			continue;
		if ((int)frame->stVFrame.u32Width == w && (int)frame->stVFrame.u32Height == h &&
			(int)frame->stVFrame.enPixelFormat == format)
			return frame;
	}
	return NULL;
}

static int ensure_h26x_staging_frame(H26xEncoderState *info)
{
	if (info->staging_frame != NULL)
		return 0;
	char name[20];
	snprintf(name, sizeof(name), "venc%.1d", info->ch);
	uint32_t size = VENC_GetPicBufferSize(info->cfg.width, info->cfg.height,
		(PIXEL_FORMAT_E)info->cfg.pixel_format, DATA_BITWIDTH_8, COMPRESS_MODE_NONE);
	int pool_id = _create_vb_pool(name, size, 1);
	if (pool_id < 0) {
		printf("[%s][%d]_create_vb_pool failed, id %d\n", __func__, __LINE__, pool_id);
		return CVI_FAILURE;
	}
	VIDEO_FRAME_INFO_S *frame = allocate_frame(
		pool_id, SIZE_S{static_cast<CVI_U32>(info->cfg.width),
			static_cast<CVI_U32>(info->cfg.height)},
		(PIXEL_FORMAT_E)info->cfg.pixel_format);
	if (frame == NULL) {
		printf("Alloc VENC staging frame failed!\r\n");
		_destroy_vb_pool(pool_id);
		return CVI_FAILURE;
	}
	info->staging_pool_id = (uint32_t)pool_id;
	info->staging_frame = frame;
	return 0;
}

int submit_h26x_frame(int ch, uint8_t *data, int w, int h, int format) {
	int res = 0;
	CVI_S32 s32Ret = CVI_SUCCESS;
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || data == NULL || format != PIXEL_FORMAT_NV21) {
		printf("Invalid param. ch:%d data:%p format:%d\r\n", ch, data, format);
		return -1;
	}

	H26xEncoderState *info = (H26xEncoderState *)&g_runtime.h26x_encoders[ch];
	if (!info->initialized || w != info->cfg.width || h != info->cfg.height || format != info->cfg.pixel_format) {
		printf("Venc frame does not match channel config: %dx%d fmt:%d\r\n", w, h, format);
		return -1;
	}
	// Keep at most one frame in flight. If the previous pop timed out, the
	// next pop should drain that frame instead of building an ever-growing
	// latency queue with stale desktop frames.
	if (info->packet_pending)
		return 0;
	if (ensure_h26x_staging_frame(info) != 0)
		return -1;
	if (!info->receiver_started) {
		VENC_RECV_PIC_PARAM_S recv_param;
		recv_param.s32RecvPicNum = -1;
		s32Ret = CVI_VENC_StartRecvFrame(ch, &recv_param);
		if (s32Ret != CVI_SUCCESS) {
			printf("CVI_VENC_StartRecvPic failed with %#x\n", s32Ret);
			return s32Ret;
		}
		info->receiver_started = 1;
	}
	VIDEO_FRAME_INFO_S *frame_info = (VIDEO_FRAME_INFO_S *)info->staging_frame;
	if (frame_info == NULL) {
		printf("frame info is null!\r\n");
		return -1;
	}

	/* H.26x deliberately uses its existing private staging block. Passing the
	 * borrowed VPSS block directly to asynchronous VENC keeps that block pinned
	 * until hardware completes; a single 1080p frame that exceeds 16.7 ms then
	 * exhausts the VPSS pool and makes fill_buffers spin. Copying here lets Core
	 * release the VPSS frame immediately after SendFrame while VENC owns only
	 * its fixed staging allocation. */
	if (frame_info->stVFrame.u32Stride[0] != (CVI_U32)w) {
		for (int row = 0; row < h * 3 / 2; ++row) {
			memcpy((uint8_t *)frame_info->stVFrame.pu8VirAddr[0]
					+ frame_info->stVFrame.u32Stride[0] * row,
				data + w * row, w);
		}
		CVI_U32 frame_size = frame_buffer_size(&frame_info->stVFrame);
		CVI_SYS_IonFlushCache(frame_info->stVFrame.u64PhyAddr[0],
			frame_info->stVFrame.pu8VirAddr[0], frame_size);
	} else {
		memcpy(frame_info->stVFrame.pu8VirAddr[0], data, w * h * 3 / 2);
		CVI_U32 frame_size = frame_buffer_size(&frame_info->stVFrame);
		CVI_SYS_IonFlushCache(frame_info->stVFrame.u64PhyAddr[0],
			frame_info->stVFrame.pu8VirAddr[0], frame_size);
	}

	s32Ret = CVI_VENC_SendFrame(ch, frame_info, 1000);
	if (s32Ret != CVI_SUCCESS) {
		printf("CVI_VENC_SendFrame failed with %#x\n", s32Ret);
		return s32Ret;
	}

	info->last_submit_ns = reader_now_ns();
	info->packet_pending = 1;

	return res;
}

static bool venc_stream_ready(int ch)
{
	VENC_CHN_STATUS_S status{};
	if (CVI_VENC_QueryStatus(ch, &status) != CVI_SUCCESS)
		return false;
	/* Vendor JPEG / sample paths only trust u32CurPacks. LeftStreamFrames
	   is documented as TODO and can stick nonzero. */
	return status.u32CurPacks > 0;
}

/* Bound path: pack.u64PTS is encode-complete (~1 ms from QueryStatus), not
   VI dqbuf. Sample VPSS CostTime and VENC HwEncTime at most twice a second.
   Do not read /proc/cvitek/vi or vi_dbg here. */
static void refresh_bound_hw_latency(H26xEncoderState *info)
{
	if (info == nullptr || !info->bound_to_capture)
		return;
	const uint64_t now = reader_now_ns();
	const uint64_t last = __atomic_load_n(&info->last_hw_sample_ns, __ATOMIC_RELAXED);
	if (last != 0 && now - last < 500000000ull)
		return;
	__atomic_store_n(&info->last_hw_sample_ns, now, __ATOMIC_RELAXED);

	uint32_t vpss_us = 0;
	if (FILE *vpss = fopen("/proc/cvitek/vpss", "r")) {
		char line[512];
		while (fgets(line, sizeof(line), vpss) != nullptr) {
			if (parse_vpss_grp_cost_us(line, info->capture_group, &vpss_us))
				break;
		}
		fclose(vpss);
	}

	uint32_t hwenc_us = 0;
	uint32_t enc_fps = 0;
	bool got_venc_perf = false;
	if (FILE *venc = fopen("/proc/cvitek/venc", "r")) {
		char line[512];
		while (fgets(line, sizeof(line), venc) != nullptr) {
			if (parse_venc_perf_line(line, info->ch, &enc_fps, &hwenc_us)) {
				got_venc_perf = true;
				break;
			}
		}
		fclose(venc);
	}
	if (got_venc_perf)
		__atomic_store_n(&info->last_enc_fps, enc_fps, __ATOMIC_RELAXED);

	/* Capture stops at VPSS output. VENC waitq/HwEncTime are encode.
	   cfg.input_fps keeps the rate seen when the encoder was created; the
	   reader follows the measured HDMI cadence. */
	const int live_fps = g_readers[info->ch].input_fps.load(std::memory_order_acquire);
	const int input_fps = live_fps > 0 ? live_fps : info->cfg.input_fps;
	uint32_t capture_us = 0;
	if (info->bound_to_vi)
		capture_us = bound_frame_period_us(input_fps);
	else
		capture_us = bound_capture_us(vpss_us, input_fps);
	if (capture_us > 0 && capture_us < 1000000u)
		__atomic_store_n(&info->last_capture_ns,
			static_cast<uint64_t>(capture_us) * 1000ull, __ATOMIC_RELAXED);
	if (hwenc_us > 0 && hwenc_us < 1000000u)
		__atomic_store_n(&info->last_encode_ns,
			static_cast<uint64_t>(hwenc_us) * 1000ull, __ATOMIC_RELAXED);
}

// Copy one access unit directly from the vendor stream into caller storage.
static int copy_h26x_packet(int ch, uint8_t *dst, int capacity,
	int wait_timeout_us, std::vector<uint8_t> *buffer = nullptr) {
	if ((!dst && !buffer) || capacity <= 0 || ch < 0 || ch >= MMF_VENC_MAX_CHN ||
		!g_runtime.h26x_encoders[ch].initialized || wait_timeout_us < 0)
		return -1;

	H26xEncoderState *info = (H26xEncoderState *)&g_runtime.h26x_encoders[ch];
	VENC_STREAM_S *stream = &info->stream;
	if (!info->packet_pending)
		return 0;
	if (info->stream_held)
		return -EBUSY;

	if (info->fd < 0)
		info->fd = CVI_VENC_GetFd(ch);
	if (info->fd < 0)
		return -1;

	struct timeval now;
	gettimeofday(&now, NULL);
	const int64_t deadline_us = wait_timeout_us > 0
		? (int64_t)now.tv_sec * 1000000 + now.tv_usec + wait_timeout_us
		: 0;

	CVI_S32 ret = CVI_FAILURE;
	uint64_t pack_ready_ns = 0;
	unsigned int busy_retries = 0;
	for (;;) {
		gettimeofday(&now, NULL);
		const int64_t remaining = wait_timeout_us > 0
			? deadline_us - ((int64_t)now.tv_sec * 1000000 + now.tv_usec)
			: 0;
		const bool past_deadline = wait_timeout_us > 0 && remaining <= 0;
		if (past_deadline)
			return 0;

		/* The driver reports already queued streams from its poll callback and
		 * wakes this fd after the bound worker publishes a new stream.  A longer
		 * watchdog retains a bounded recovery path without issuing QueryStatus on
		 * every millisecond of a normal 60 fps frame interval. */
		struct pollfd pfd{};
		pfd.fd = info->fd;
		pfd.events = POLLIN;
		const int64_t poll_us = wait_timeout_us > 0
			? (remaining < kVencPollWatchdogUs ? remaining : kVencPollWatchdogUs)
			: 0;
		const int timeout_ms = static_cast<int>((poll_us + 999) / 1000);
		const int poll_ret = poll(&pfd, 1, timeout_ms);
		if (poll_ret < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (poll_ret == 0) {
			if (wait_timeout_us <= 0)
				return 0;
			/* A timeout is exceptional with the fixed bound-mode driver. Check
			 * status once as a watchdog for older or missed-wakeup drivers. */
			if (!venc_stream_ready(ch)) {
				refresh_bound_hw_latency(info);
				continue;
			}
		} else {
			if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
				return -1;
			if (!(pfd.revents & (POLLIN | POLLRDNORM)))
				continue;
		}
		if (pack_ready_ns == 0)
			pack_ready_ns = reader_now_ns();

		stream->pstPack = info->packs;
		/* Bound input has a separate kernel encoder worker: poll waits for
		 * its published stream, and GetStream must not wait on its codec lock.
		 * Manual VI input has no such worker. Its fd marks submitted input,
		 * so GetStream must wait for the hardware interrupt to finish it. */
        const int stream_wait_ms = info->bound_to_vi && wait_timeout_us > 0
            ? static_cast<int>((remaining + 999) / 1000) : 0;
		ret = CVI_VENC_GetStream(ch, stream, stream_wait_ms);
		if (ret == CVI_ERR_VENC_BUSY) {
			if (wait_timeout_us <= 0 || past_deadline)
				return 0;
			/* The SG2002 VENC fd can remain readable while the bind worker is
			 * between access units.  A tight GetStream retry then turns a stalled
			 * encoder into a userspace busy loop (and can starve UAC ISO work).
			 * Give the first few retries a short latency-friendly delay, then
			 * back off to 5 ms when the fd's readiness is clearly stale. */
			++busy_retries;
			const useconds_t retry_us = busy_retries <= 3 ? 1000 : 5000;
			usleep(retry_us);
			continue;
		}
		if (ret != CVI_SUCCESS)
			return -1;
		busy_retries = 0;
		break;
	}
	if (!info->bound_to_capture)
		info->packet_pending = 0;
	info->stream_held = 1;
	if (stream->u32PackCount == 0 || stream->u32PackCount > MMF_VENC_INTERNAL_PACKS) {
		(void)release_h26x_packet(ch);
		return -1;
	}
	CVI_U32 total = 0;
	for (CVI_U32 index = 0; index < stream->u32PackCount; ++index) {
		VENC_PACK_S *pack = &stream->pstPack[index];
		if (pack->u32Offset > pack->u32Len) {
			(void)release_h26x_packet(ch);
			return -1;
		}
		CVI_U32 size = pack->u32Len - pack->u32Offset;
		if (size > (CVI_U32)capacity - total) {
			(void)release_h26x_packet(ch);
			return -2;
		}
		if (size > 0) {
			if (!pack->pu8Addr) {
				(void)release_h26x_packet(ch);
				return -1;
			}
		}
		total += size;
	}
	if (total == 0) {
		(void)release_h26x_packet(ch);
		return -EIO;
	}
	if (buffer != nullptr) {
		try {
			buffer->resize(total);
		} catch (const std::bad_alloc &) {
			(void)release_h26x_packet(ch);
			return -ENOMEM;
		}
		dst = buffer->data();
	}
	CVI_U32 offset = 0;
	for (CVI_U32 index = 0; index < stream->u32PackCount; ++index) {
		const VENC_PACK_S &pack = stream->pstPack[index];
		const CVI_U32 size = pack.u32Len - pack.u32Offset;
		if (size != 0)
			memcpy(dst + offset, pack.pu8Addr + pack.u32Offset, size);
		offset += size;
	}
	const uint64_t done_ns = reader_now_ns();
	/* Unbound: SendFrame → GetStream. Bound encode comes from VENC
	   HwEncTime; pack.u64PTS is encode-complete and is not capture. */
	if (!info->bound_to_capture || info->bound_to_vi) {
		uint64_t encode_start_ns = info->last_submit_ns;
		if (encode_start_ns == 0)
			encode_start_ns = pack_ready_ns;
		if (encode_start_ns > 0 && done_ns > encode_start_ns) {
			const uint64_t encode_ns = done_ns - encode_start_ns;
			if (encode_ns < 1000000000ull)
				__atomic_store_n(&info->last_encode_ns, encode_ns,
					__ATOMIC_RELAXED);
		}
	}
	info->last_submit_ns = 0;
	return (int)total;
}

int read_h26x_packet(int ch, uint8_t *dst, int capacity) {
	return copy_h26x_packet(ch, dst, capacity, 80 * 1000);
}

int read_manual_h26x_frame(int ch, uint8_t *dst, int capacity, int timeout_ms)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || !dst || capacity <= 0 ||
	    timeout_ms <= 0 || timeout_ms > 1000)
		return -EINVAL;
	auto &info = g_runtime.h26x_encoders[ch];
	if (!info.initialized || info.bound_to_capture || !info.packet_pending)
		return -EINVAL;
	const auto deadline = std::chrono::steady_clock::now() +
		std::chrono::milliseconds(timeout_ms);
	int total = 0;
	while (total < capacity) {
		const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
			deadline - std::chrono::steady_clock::now()).count();
		if (remaining <= 0)
			return -ETIMEDOUT;
		const int got = copy_h26x_packet(ch, dst + total, capacity - total,
			static_cast<int>(std::min<int64_t>(remaining, 80000)));
		if (got < 0)
			return got;
		if (got == 0)
			continue;
		const bool picture = annexb_has_vcl(dst + total, got,
			info.codec == H26xCodec::H265);
		if (release_h26x_packet(ch) != 0)
			return -EIO;
		total += got;
		if (picture)
			return total;
		// GetStream can return standalone SPS/PPS before the one submitted
		// picture. Keep draining that picture, without submitting another one.
		info.packet_pending = 1;
	}
	return -2;
}

static int copy_and_release_h26x_packet(int ch, uint8_t *dst, int capacity,
	int first_wait_timeout_us) {
	int result = copy_h26x_packet(
		ch, dst, capacity, first_wait_timeout_us);
	if (result <= 0)
		return result;
	if (release_h26x_packet(ch) != 0)
		return -1;
	refresh_h26x_hw_latency(ch);
	/* H.264/H.265 P frames form a reference chain.  Returning a newer access
	 * unit after silently discarding an older P frame produces an undecodable
	 * stream even when it lowers the apparent queue latency.  Consume exactly
	 * one complete access unit per call; explicit drain sites request a fresh
	 * IDR before forwarding video again. */
	return result;
}

int read_latest_h26x_packet(int ch, uint8_t *dst, int capacity) {
	return copy_and_release_h26x_packet(ch, dst, capacity, 80 * 1000);
}

static int read_h26x_packet_into(int ch, std::vector<uint8_t> &buffer) {
	const int result = copy_h26x_packet(ch, nullptr,
		static_cast<int>(kReaderPacketCapacity), 80 * 1000, &buffer);
	if (result <= 0)
		return result;
	if (release_h26x_packet(ch) != 0)
		return -1;
	refresh_h26x_hw_latency(ch);
	return result;
}

static int read_vi_direct_packet(int ch, std::vector<uint8_t> &buffer)
{
    auto &info = g_runtime.h26x_encoders[ch];
    auto &reader = g_readers[ch];
    if (reader.vi_frame_held && reader.vi_picture_complete && !info.stream_held) {
        if (release_direct_vi_frame(reader) != 0) return -EIO;
        info.packet_pending = false;
    }
    if (!reader.vi_frame_held) {
        reader.vi_frame = {};
        if (CVI_VI_GetChnFrame(0, 0, &reader.vi_frame, 40) != CVI_SUCCESS)
            return 0;
        reader.vi_frame_held = true;
        auto &frame = reader.vi_frame.stVFrame;
        const uint32_t stride = onekvm::vi_packed_stride(frame.u32Width, frame.u32Height);
        if (!stride || !frame.u64PhyAddr[0] ||
            frame.u32Width != static_cast<uint32_t>(info.cfg.width) ||
            frame.u32Height != static_cast<uint32_t>(info.cfg.height) ||
            frame.s16OffsetTop || frame.s16OffsetLeft) {
            (void)release_direct_vi_frame(reader);
            return -ENOTSUP;
        }
        if (!onekvm::keep_vi_frame(frame.u32TimeRef,
                reader.input_fps.load(std::memory_order_acquire), info.cfg.output_fps))
            return release_direct_vi_frame(reader);
        // The existing HDMI bypass writer produces UYVY. Some vendor
        // descriptors label it NV21; describe the actual DMA layout instead.
        frame.enPixelFormat = PIXEL_FORMAT_UYVY;
        frame.u32Stride[0] = stride;
        frame.u32Length[0] = stride * frame.u32Height;
        for (int i = 0; i < 3; ++i) frame.pu8VirAddr[i] = nullptr;
        frame.u64PhyAddr[1] = frame.u64PhyAddr[2] = 0;
        frame.u32Stride[1] = frame.u32Stride[2] = 0;
        frame.u32Length[1] = frame.u32Length[2] = 0;
    }
    if (!reader.vi_submitted) {
        // Even a send timeout can leave hardware using the VI buffer. Keep
        // the lease until VCL completion, or a successful final ResetChn.
        reader.vi_submitted = true;
        reader.vi_picture_complete = false;
        info.packet_pending = true;
        info.last_submit_ns = reader_now_ns();
        const int ret = CVI_VENC_SendFrame(ch, &reader.vi_frame, 100);
        if (ret == CVI_ERR_VENC_FRC_NO_ENC) {
            reader.vi_picture_complete = true; // Explicitly not submitted.
            info.packet_pending = false;
            return release_direct_vi_frame(reader);
        }
        if (ret != CVI_SUCCESS) {
            std::fprintf(stderr, "OneKVM: VI-direct SendFrame failed %#x\n", ret);
            return -EIO;
        }
    }
    const int got = copy_h26x_packet(ch, nullptr, kReaderPacketCapacity,
        80000, &buffer);
    if (got <= 0) return got;
    const bool picture = annexb_has_vcl(buffer.data(), buffer.size(), true);
    reader.vi_picture_complete = picture;
    if (release_h26x_packet(ch) != 0) return -EIO;
    if (!picture) {
        if (reader.vi_headers.size() + buffer.size() > kReaderPacketCapacity)
            return -EOVERFLOW;
        reader.vi_headers.insert(reader.vi_headers.end(), buffer.begin(), buffer.end());
        return 0;
    }
    if (!reader.vi_headers.empty()) {
        if (reader.vi_headers.size() + buffer.size() > kReaderPacketCapacity)
            return -EOVERFLOW;
        buffer.insert(buffer.begin(), reader.vi_headers.begin(), reader.vi_headers.end());
        reader.vi_headers.clear();
    }
    if (release_direct_vi_frame(reader) != 0) return -EIO;
    info.packet_pending = false;
    const int input_fps = reader.input_fps.load(std::memory_order_acquire);
    if (input_fps > 0)
        __atomic_store_n(&info.last_capture_ns, 1000000000ull / input_fps, __ATOMIC_RELAXED);
    return static_cast<int>(buffer.size());
}

int read_latest_h26x_packet_nowait(int ch, uint8_t *dst, int capacity) {
	return copy_and_release_h26x_packet(ch, dst, capacity, 0);
}

int drain_h26x_packets(int ch, uint8_t *scratch, int capacity) {
	int drained = 0;
	while (drained < MMF_VENC_INTERNAL_PACKS) {
		int result = copy_h26x_packet(ch, scratch, capacity, 0);
		if (result == 0)
			break;
		/* pop_into already releases an access unit that does not fit. Draining
		 * is intentionally destructive, so count it and keep emptying the queue. */
		if (result == -2) {
			++drained;
			continue;
		}
		if (result < 0)
			return result;
		if (release_h26x_packet(ch) != 0)
			return -1;
		++drained;
	}
	return drained;
}

int release_h26x_packet(int ch) {
	CVI_S32 s32Ret = CVI_SUCCESS;
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || !g_runtime.h26x_encoders[ch].initialized) {
		printf("Invalid venc ch:%d\r\n", ch);
		return -1;
	}

	H26xEncoderState *info = (H26xEncoderState *)&g_runtime.h26x_encoders[ch];
	VENC_STREAM_S *venc_stream = (VENC_STREAM_S *)&g_runtime.h26x_encoders[ch].stream;
	if (!info->stream_held) {
		return s32Ret;
	}

	s32Ret = CVI_VENC_ReleaseStream(ch, venc_stream);
	if (s32Ret != CVI_SUCCESS) {
		printf("CVI_VENC_ReleaseStream failed with %#x\n", s32Ret);
		return s32Ret;
	}

	venc_stream->u32PackCount = 0;
	venc_stream->pstPack = info->packs;
	info->stream_held = 0;
	return s32Ret;
}

bool hevc_vi_direct_supported()
{
    const char *override = std::getenv("ONEKVM_HEVC_VI_DIRECT");
    if (override && std::strcmp(override, "0") == 0) return false;
    FILE *cap = std::fopen("/sys/module/soph_vc_driver/parameters/hevc_packed_source", "r");
    if (!cap) return false;
    const int value = std::fgetc(cap);
    std::fclose(cap);
    return value == 'Y';
}

static bool can_capture_vi_direct(const H26xEncoderState &info, int channel)
{
    return info.codec == H26xCodec::H265 && !info.vi_direct_disabled &&
        info.cfg.width <= 1920 && info.cfg.height <= 1080 &&
        !info.receiver_started && !g_runtime.jpeg_initialized &&
        info.cfg.width == static_cast<int>(g_runtime.vi_size.u32Width) &&
        info.cfg.height == static_cast<int>(g_runtime.vi_size.u32Height) &&
        !g_capture_options.mirror[channel] && !g_capture_options.flip[channel] &&
        hevc_vi_direct_supported();
}

static int set_isolated_input(int ch, bool isolated)
{
    VENC_CHN_ATTR_S attr{};
    int ret = CVI_VENC_GetChnAttr(ch, &attr);
    if (ret != CVI_SUCCESS) return ret;
    attr.stVencAttr.bIsoSendFrmEn = isolated ? CVI_TRUE : CVI_FALSE;
    return CVI_VENC_SetChnAttr(ch, &attr);
}

int bind_h26x_to_capture(int ch, int vpss_group, int vpss_channel) {
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || vpss_group < 0 ||
		vpss_channel < 0 || vpss_channel >= MMF_VI_MAX_CHN ||
		!g_runtime.h26x_encoders[ch].initialized || !capture_channel_open(vpss_channel))
		return -1;
	H26xEncoderState *info = &g_runtime.h26x_encoders[ch];
	const bool want_vi = info->bound_to_vi || can_capture_vi_direct(*info, vpss_channel);
	if (info->bound_to_capture) {
		if (want_vi == info->bound_to_vi &&
			info->capture_group == vpss_group &&
			info->capture_channel == vpss_channel) {
			if (want_vi) {
				if (enable_vi_dma() != 0)
					return -1;
			} else if (resume_vi_dma() != 0 ||
				   resume_vpss_channel(vpss_channel) != 0) {
				return -1;
			}
			return start_h26x_reader(ch);
		}
		if (unbind_h26x_from_capture(ch) != 0)
			return -1;
	}
	CVI_S32 ret = CVI_SUCCESS;
	const bool start_worker = !info->receiver_started;
	if (info->fd >= 0) {
		CVI_VENC_CloseFd(ch);
		info->fd = -1;
	}
	VENC_RECV_PIC_PARAM_S recv_param;
	recv_param.s32RecvPicNum = -1;
	bool bound_vi = false;
    if (want_vi) {
        VPSS_CHN_ATTR_S attr{};
        if (CVI_VPSS_GetChnAttr(vpss_group, vpss_channel, &attr) == CVI_SUCCESS &&
            !attr.bMirror && !attr.bFlip && attr.enPixelFormat == PIXEL_FORMAT_NV21 &&
            enable_vi_dma() == 0 && pause_vpss_channel(vpss_channel) == 0 &&
            capture_use_vi_frames() == 0 && set_isolated_input(ch, true) == 0) {
            bound_vi = true;
            g_readers[ch].input_fps.store(attr.stFrameRate.s32SrcFrameRate,
                std::memory_order_release);
            std::fprintf(stderr, "OneKVM: HEVC VI-direct %dx%d (native UYVY lease)\n",
                info->cfg.width, info->cfg.height);
        } else {
            (void)capture_use_vi_frames();
            if (set_isolated_input(ch, false) != 0) return -1;
        }
    }
	if (!bound_vi) {
		if (resume_vi_dma() != 0)
			return -1;
		if (resume_vpss_channel(vpss_channel) != 0)
			return -1;
		VPSS_CHN_ATTR_S attr;
		ret = CVI_VPSS_GetChnAttr(vpss_group, vpss_channel, &attr);
		if (ret != CVI_SUCCESS) {
			(void)pause_vpss_channel(vpss_channel);
			return ret;
		}
		/* Keep one userspace dequeue slot while bound so source_snapshot
		 * can borrow the current VPSS output without changing channel
		 * attributes in the hot H.26x path. The private three-block pool
		 * already accounts for producer, bound VENC, and one short-lived
		 * userspace borrower. */
		g_readers[ch].input_fps.store(attr.stFrameRate.s32SrcFrameRate,
			std::memory_order_release);
		if (attr.u32Depth != MMF_VPSS_LOW_LATENCY_DEPTH) {
			attr.u32Depth = MMF_VPSS_LOW_LATENCY_DEPTH;
			ret = CVI_VPSS_SetChnAttr(vpss_group, vpss_channel, &attr);
			if (ret != CVI_SUCCESS) {
				(void)pause_vpss_channel(vpss_channel);
				return ret;
			}
		}
		if (!g_runtime.vi_bound_to_vpss &&
		    capture_use_vi_frames() != 0) {
			(void)pause_vpss_channel(vpss_channel);
			return -1;
		}
		ret = SAMPLE_COMM_VPSS_Bind_VENC(vpss_group, vpss_channel, ch);
		if (ret != CVI_SUCCESS) {
			printf("VPSS(%d,%d) bind VENC(%d) failed with %#x\n",
				vpss_group, vpss_channel, ch, ret);
			(void)pause_vpss_channel(vpss_channel);
			return ret;
		}
	}
	if (start_worker) {
		ret = CVI_VENC_StartRecvFrame(ch, &recv_param);
		if (ret != CVI_SUCCESS) {
            if (bound_vi) {
                (void)capture_use_vi_frames();
                (void)set_isolated_input(ch, false);
            } else {
                SAMPLE_COMM_VPSS_UnBind_VENC(vpss_group, vpss_channel, ch);
            }
			CVI_VENC_ResetChn(ch);
			if (!bound_vi)
				(void)pause_vpss_channel(vpss_channel);
			return ret;
		}
		info->receiver_started = 1;
	}
	info->bound_to_capture = 1;
	info->bound_to_vi = bound_vi;
	info->capture_group = (uint8_t)vpss_group;
	info->capture_channel = (uint8_t)vpss_channel;
	info->packet_pending = 1;
	/* A newly started worker emits a complete parameter-set + IDR access unit
	 * for its first frame.  Requesting another IDR here races that pending AU:
	 * the vendor recovery path discards it and the replacement carries SPS but
	 * no PPS.  Existing workers still need an explicit IDR when they are rebound
	 * after an idle or placeholder interval. */
	/* Manual VI input requests an IDR before its first submission. VPSS
	   startup keeps the natural complete parameter-set + IDR access unit. */
    const int started = start_h26x_reader(ch, bound_vi || !start_worker);
    if (started != 0)
        (void)unbind_h26x_from_capture(ch);
    return started;
}

int rebind_h26x_to_vpss(int ch)
{
    if (ch < 0 || ch >= MMF_VENC_MAX_CHN) return -EINVAL;
    auto &info = g_runtime.h26x_encoders[ch];
    if (!info.initialized || !info.bound_to_vi) return 0;
    const int group = info.capture_group, channel = info.capture_channel;
    const uint64_t last_live = g_readers[ch].last_packet_ns.load(std::memory_order_acquire);
    // A mode change must join the sole producer before changing its source,
    // input isolation or the VI/VPSS topology.
    if (unbind_h26x_from_capture(ch) != 0) return -1;
    info.vi_direct_disabled = true;
    if (set_isolated_input(ch, false) != 0) return -1;
    const int ret = bind_h26x_to_capture(ch, group, channel);
    uint64_t empty = 0;
    if (ret == 0 && last_live != 0)
        g_readers[ch].last_packet_ns.compare_exchange_strong(empty, last_live,
            std::memory_order_release, std::memory_order_relaxed);
    return ret;
}

bool h26x_vi_direct_failed(int ch)
{
    return ch >= 0 && ch < MMF_VENC_MAX_CHN &&
        g_runtime.h26x_encoders[ch].bound_to_vi &&
        g_readers[ch].read_error.load(std::memory_order_acquire) < 0;
}

int yield_h26x_vi_direct()
{
    for (int ch = 0; ch < MMF_VENC_MAX_CHN; ++ch) {
        if (g_runtime.h26x_encoders[ch].initialized &&
            g_runtime.h26x_encoders[ch].bound_to_vi &&
            rebind_h26x_to_vpss(ch) != 0)
            return -1;
    }
    return 0;
}

void set_h26x_capture_input_fps(int channel, int fps)
{
    for (int ch = 0; ch < MMF_VENC_MAX_CHN; ++ch) {
        const auto &info = g_runtime.h26x_encoders[ch];
        if (info.initialized && info.bound_to_capture && info.capture_channel == channel)
            g_readers[ch].input_fps.store(fps, std::memory_order_release);
    }
}

/* A live H.265 VI-direct reader consumes VI frames itself: no VPSS channel
   or bound VENC shows that VI is in use. Parking keeps VI and only sets
   discard, so only a reader that is not discarding counts as live. */
bool h26x_vi_direct_streaming(void)
{
	for (int ch = 0; ch < MMF_VENC_MAX_CHN; ++ch) {
		const H26xEncoderState &info = g_runtime.h26x_encoders[ch];
		if (info.initialized && info.bound_to_capture && info.bound_to_vi &&
		    !g_readers[ch].discard.load(std::memory_order_acquire))
			return true;
	}
	return false;
}

bool h26x_bound_to_vi(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return false;
	return g_runtime.h26x_encoders[ch].bound_to_vi;
}

int unbind_h26x_from_capture(int ch) {
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || !g_runtime.h26x_encoders[ch].initialized)
		return -1;
	H26xEncoderState *info = &g_runtime.h26x_encoders[ch];
	if (!info->bound_to_capture) {
		park_unbound_vpss_channels();
		return 0;
	}
	const int vpss_group = info->capture_group;
	const int vpss_channel = info->capture_channel;
    if (info->bound_to_vi) stop_h26x_reader(ch);
	if (info->stream_held && release_h26x_packet(ch) != 0)
		return -1;
	/* Disconnect only the producer.  CVITEK's VENC worker is not restart-safe:
	 * after StopRecvFrame a later StartRecvFrame can return success while the
	 * worker remains absent, causing VPSS to fill the VENC waitq.  Keep the
	 * worker idle here and stop it exactly once when the channel is destroyed. */
	if (info->fd >= 0) {
		CVI_VENC_CloseFd(ch);
		info->fd = -1;
	}
    CVI_S32 ret = CVI_SUCCESS;
    if (info->bound_to_vi) {
        stop_h26x_reader(ch);
        ret = abandon_direct_vi_picture(ch, info, g_readers[ch]);
        if (ret == CVI_SUCCESS && release_direct_vi_frame(g_readers[ch]) != 0)
            return -EBUSY;
        if (ret == CVI_SUCCESS && info->receiver_started) {
            ret = CVI_VENC_StopRecvFrame(ch);
            if (ret == CVI_SUCCESS) info->receiver_started = false;
        }
    } else {
        ret = SAMPLE_COMM_VPSS_UnBind_VENC(vpss_group, vpss_channel, ch);
    }
	if (ret != CVI_SUCCESS) {
		printf("%s unbind VENC(%d) failed with %#x\n",
			info->bound_to_vi ? "VI" : "VPSS", ch, ret);
		return ret;
	}
	if (info->bound_to_vi)
		(void)capture_use_vi_frames();
	info->bound_to_capture = 0;
	info->bound_to_vi = false;
	info->packet_pending = 0;
	info->capture_group = 0;
	info->capture_channel = 0;

	/* SYS unbind only. DisableChn belongs to park_h26x / idle: a live
	   VI-direct fallback or placeholder rebind still needs DMA, and
	   CSI 0x0 from a paused VI looks like a hung CSIBDG to the watcher. */
	park_unbound_vpss_channels();
	return 0;
}

int park_h26x_capture(int ch) {
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN ||
		!g_runtime.h26x_encoders[ch].initialized)
		return -1;
	H26xEncoderState *info = &g_runtime.h26x_encoders[ch];
	if (!info->bound_to_capture) {
		park_unbound_vpss_channels();
		return pause_vi_dma();
	}
	H26xReader &reader = g_readers[ch];
	/* A running reader owns GetStream through ReleaseStream, including the
	 * copy from the vendor mapping. ReleaseStream can restore the kernel
	 * address in a pack and unmap it while the reader is copying. Let the
	 * reader finish that copy and drain any late access units. */
	if (!reader.running.load(std::memory_order_acquire) &&
	    info->stream_held && release_h26x_packet(ch) != 0)
		return -1;
	reader.discard.store(true, std::memory_order_release);
    if (info->bound_to_vi) {
        notify_h26x_reader(reader);
        return 0;
    }
	if (pause_vi_dma() != 0)
		return -1;
	const int ret = pause_vpss_channel(info->capture_channel);
	if (ret != 0)
		return ret;
	/* Keep the sole GetStream owner alive across idle. A vendor GetStream can
	 * remain inside EnterVcodecLock despite a zero timeout, so joining it from a
	 * snapshot or disconnect path can block the MMF control plane. */
	{
		std::lock_guard<std::mutex> lock(reader.mu);
		clear_reader_queue(reader);
	}
	notify_h26x_reader(reader);
	return 0;
}

void h26x_reader_want_idr(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return;
	H26xReader &reader = g_readers[ch];
	/* Request an IDR without discarding the P-frame chain. Dropping every
	   non-key AU here turns a PLI/keyframe hint into ~1 FPS (GOP cadence). */
	reader.want_idr.store(true, std::memory_order_relaxed);
	notify_h26x_reader(reader);
}

void h26x_reader_force_idr(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return;
	H26xReader &reader = g_readers[ch];
	reader.want_idr.store(true, std::memory_order_relaxed);
	reader.force_idr.store(true, std::memory_order_release);
	notify_h26x_reader(reader);
}

int request_h26x_idr(int ch) {
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || !g_runtime.h26x_encoders[ch].initialized)
		return -1;
	h26x_reader_want_idr(ch);
	H26xReader &reader = g_readers[ch];
	/* A running reader owns codec control between complete pictures. Direct
     * GetStream may hold the codec state while finishing an interrupt; never
     * enter it concurrently from the subscriber/control thread. */
    if (reader.running.load(std::memory_order_acquire))
        return 0;
	return CVI_VENC_RequestIDR(ch, CVI_TRUE);
}

constexpr uint32_t kH26xRcFpsGop = 1u << 0;
constexpr uint32_t kH26xRcBitrate = 1u << 1;
constexpr uint32_t kH26xRcQp = 1u << 2;

static int apply_h26x_rate_control(int ch, int output_fps, int gop,
	int bitrate_kbps, int initial_qp, int min_qp, int max_qp, bool frame_skip,
	bool adaptive_compression, uint32_t mask)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || !g_runtime.h26x_encoders[ch].initialized)
		return -1;
	if (mask == 0)
		return 0;
	auto &encoder = g_runtime.h26x_encoders[ch];
	H26xEncoderConfig &cfg = encoder.cfg;
	if ((mask & kH26xRcFpsGop) != 0) {
		output_fps = clamp_output_fps(output_fps, cfg.width, cfg.height);
		if (output_fps <= 0)
			return -1;
		if (gop <= 0)
			gop = default_gop_frames(output_fps);
	} else {
		output_fps = cfg.output_fps;
		gop = cfg.gop;
	}
	if ((mask & kH26xRcBitrate) != 0 && bitrate_kbps <= 0)
		return -1;
	if ((mask & kH26xRcBitrate) == 0) {
		bitrate_kbps = cfg.bitrate_kbps;
		frame_skip = cfg.frame_skip;
	}

	const RateControl rc = (mask & kH26xRcQp) != 0 ?
		RateControl{initial_qp, min_qp, max_qp} : encoder.rate_control;
	if ((mask & (kH26xRcFpsGop | kH26xRcBitrate)) != 0) {
		H26xEncoderConfig next = cfg;
		next.output_fps = output_fps;
		next.gop = gop;
		next.bitrate_kbps = bitrate_kbps;
		next.frame_skip = frame_skip;
		if ((mask & kH26xRcQp) != 0)
			next.adaptive_compression = adaptive_compression;
		VENC_CHN_ATTR_S attr{};
		CVI_S32 ret = CVI_VENC_GetChnAttr(ch, &attr);
		if (ret != CVI_SUCCESS) {
			printf("CVI_VENC_GetChnAttr [%d] failed with %d\n", ch, ret);
			return ret;
		}
		const CVI_U32 src_fps = static_cast<CVI_U32>(
			venc_src_fps(output_fps, cfg.width, cfg.height));
		if (attr.stVencAttr.enType == PT_H264 &&
		    attr.stRcAttr.enRcMode == VENC_RC_MODE_H264VBR) {
			attr.stRcAttr.stH264Vbr.u32SrcFrameRate = src_fps;
			attr.stRcAttr.stH264Vbr.fr32DstFrameRate = output_fps;
			attr.stRcAttr.stH264Vbr.u32Gop = static_cast<CVI_U32>(gop);
			attr.stRcAttr.stH264Vbr.u32MaxBitRate = bitrate_kbps;
		} else if (attr.stVencAttr.enType == PT_H265 &&
			   attr.stRcAttr.enRcMode == VENC_RC_MODE_H265AVBR) {
			attr.stRcAttr.stH265AVbr.u32SrcFrameRate = src_fps;
			attr.stRcAttr.stH265AVbr.fr32DstFrameRate = output_fps;
			attr.stRcAttr.stH265AVbr.u32Gop = static_cast<CVI_U32>(gop);
			attr.stRcAttr.stH265AVbr.u32MaxBitRate = bitrate_kbps;
			// The first update after disabling must undo the old low-band delta.
			if ((cfg.adaptive_compression || next.adaptive_compression) &&
			    attr.stGopAttr.enGopMode == VENC_GOPMODE_NORMALP) {
				auto &delta = attr.stGopAttr.stNormalP.s32IPQpDelta;
				delta = hevc_ip_qp_delta(next, rc, delta);
			}
		} else {
			return -1;
		}
		ret = CVI_VENC_SetChnAttr(ch, &attr);
		if (ret != CVI_SUCCESS) {
			printf("CVI_VENC_SetChnAttr [%d] rc failed with %d\n", ch, ret);
			return ret;
		}
		/* The threshold follows the bitrate and the skip limit follows fps. */
		if ((bitrate_kbps != cfg.bitrate_kbps || frame_skip != cfg.frame_skip ||
		     hevc_skip_limit(cfg) != hevc_skip_limit(next)) &&
		    _set_venc_frame_lost(ch, &next) != CVI_SUCCESS)
			next.frame_skip = cfg.frame_skip;
		cfg = next;
		printf("OneKVM: VENC ch %d fps %d gop %d bitrate %d kbps%s\n",
			ch, output_fps, gop, bitrate_kbps,
			cfg.frame_skip ? " (skip over cap)" : "");
	}

	const auto &current_rc = encoder.rate_control;
	if ((mask & kH26xRcQp) == 0 ||
	    (initial_qp == current_rc.initial_qp && min_qp == current_rc.min_qp && max_qp == current_rc.max_qp))
		return 0;
	const int ret = _set_venc_rc_param(ch, &cfg, &rc);
	if (ret == 0) {
		encoder.rate_control = rc;
	}
	return ret;
}

int set_h26x_output_fps(int ch, int output_fps, int gop)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return -1;
	if (output_fps <= 0)
		return -1;
	if (gop <= 0)
		gop = default_gop_frames(output_fps);
	H26xReader &reader = g_readers[ch];
	reader.pending_gop.store(gop, std::memory_order_relaxed);
	reader.pending_output_fps.store(output_fps, std::memory_order_relaxed);
	reader.pending_rc_mask.fetch_or(kH26xRcFpsGop, std::memory_order_release);
	notify_h26x_reader(reader);
	return 0;
}

int set_h26x_rate_control(int ch, int output_fps, int gop, int bitrate_kbps,
	int initial_qp, int min_qp, int max_qp, bool frame_skip, bool adaptive_compression)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return -1;
	if (output_fps <= 0)
		return -1;
	if (gop <= 0)
		gop = default_gop_frames(output_fps);
	H26xReader &reader = g_readers[ch];
	reader.pending_gop.store(gop, std::memory_order_relaxed);
	reader.pending_output_fps.store(output_fps, std::memory_order_relaxed);
	if (bitrate_kbps > 0) {
		reader.pending_bitrate_kbps.store(bitrate_kbps, std::memory_order_relaxed);
		reader.pending_frame_skip.store(frame_skip, std::memory_order_relaxed);
	}
	reader.pending_initial_qp.store(initial_qp, std::memory_order_relaxed);
	reader.pending_min_qp.store(min_qp, std::memory_order_relaxed);
	reader.pending_max_qp.store(max_qp, std::memory_order_relaxed);
	reader.pending_adaptive_compression.store(adaptive_compression, std::memory_order_relaxed);
	uint32_t mask = kH26xRcFpsGop | kH26xRcQp;
	if (bitrate_kbps > 0)
		mask |= kH26xRcBitrate;
	reader.pending_rc_mask.fetch_or(mask, std::memory_order_release);
	notify_h26x_reader(reader);
	return 0;
}

int start_h26x_reader(int ch, bool request_idr)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return -EINVAL;
	H26xReader &reader = g_readers[ch];
	std::lock_guard<std::mutex> join_lock(reader.join_mu);
	try {
		if (!reader.packet_pool)
			reader.packet_pool = std::make_shared<onekvm::EncodedPacketPool>(
				kReaderPacketCapacity);
	} catch (const std::bad_alloc &) {
		reader.read_error.store(-ENOMEM, std::memory_order_release);
		notify_h26x_reader(reader);
		return reader.read_error.load(std::memory_order_acquire);
	}
	ensure_h26x_ready_event(reader);
	if (reader.running.load(std::memory_order_acquire)) {
		{
			std::lock_guard<std::mutex> lock(reader.mu);
			/* A discard reader deliberately does not publish queued AUs, so its
			 * last_packet_ns describes the pre-idle stream.  Treat reconnect as a
			 * fresh admission: encoder_read_bound() will then use bound_since_ns
			 * and wait for the forced recovery IDR instead of mistaking the stale
			 * timestamp for a dead live input and switching to the placeholder. */
			reader.last_packet_ns.store(0, std::memory_order_relaxed);
			reader.read_error.store(0, std::memory_order_release);
			if (request_idr) {
				reader.want_idr.store(true, std::memory_order_relaxed);
				reader.force_idr.store(true, std::memory_order_release);
			}
			reader.discard.store(false, std::memory_order_release);
		}
		wake_idle_h26x_reader(reader);
		notify_h26x_reader(reader);
		return reader.read_error.load(std::memory_order_acquire);
	}
	if (reader.thread.joinable())
		reader.thread.join();
	reader.stop.store(false, std::memory_order_relaxed);
	reader.last_packet_ns.store(0, std::memory_order_relaxed);
	reader.last_drain_ns.store(0, std::memory_order_relaxed);
	reader.read_error.store(0, std::memory_order_relaxed);
	reader.want_idr.store(true, std::memory_order_relaxed);
	reader.force_idr.store(false, std::memory_order_relaxed);
	reader.discard.store(false, std::memory_order_relaxed);
	{
		std::lock_guard<std::mutex> lock(reader.mu);
		clear_reader_queue(reader);
	}
	reader.running.store(true, std::memory_order_release);
	try {
	reader.thread = std::thread([ch, request_idr]() {
		H26xReader &self = g_readers[ch];
		try {
		std::vector<uint8_t> scratch = take_reader_buffer(self);
		AnnexBParameterSets parameter_sets;
		bool idr_ioctl_sent = !request_idr;
		if (request_idr) {
			/* This is the reader's own between-GetStream request.  Calling
			 * request_h26x_idr() here would mistake it for a subscriber's
			 * concurrent startup request and coalesce it while last_packet_ns is
			 * still zero, so an existing worker rebound after idle would wait for
			 * the natural GOP instead of receiving the requested recovery IDR. */
			if (CVI_VENC_RequestIDR(ch, CVI_TRUE) != CVI_SUCCESS)
				printf("OneKVM: reader IDR request failed on ch %d\n", ch);
			else
				idr_ioctl_sent = true;
		}
		while (!self.stop.load(std::memory_order_relaxed)) {
            try {
            // A failed ReleaseStream keeps ownership; retry before GetStream.
            if (g_runtime.h26x_encoders[ch].stream_held && release_h26x_packet(ch) != 0) {
                self.read_error.store(-EIO, std::memory_order_release);
                notify_h26x_reader(self);
                usleep(5000);
                continue;
            }
            if (self.discard.load(std::memory_order_acquire) &&
                g_runtime.h26x_encoders[ch].bound_to_vi && !self.vi_submitted) {
                wait_idle_h26x_reader(ch, self);
                continue;
            }
			if (self.discard.load(std::memory_order_acquire) &&
                !g_runtime.h26x_encoders[ch].bound_to_vi) {
				const int discarded = read_h26x_packet_into(ch, scratch);
				if (discarded > 0) {
					self.last_drain_ns.store(
						reader_now_ns(), std::memory_order_release);
					self.cv.notify_all();
				}
                if (discarded <= 0) wait_idle_h26x_reader(ch, self);
				continue;
			}
            // A parameter-set pack is not picture completion. Finish its
            // pending VI picture before any RC/IDR ioctl changes codec state.
            if (!g_runtime.h26x_encoders[ch].bound_to_vi || !self.vi_submitted) {
			if (self.force_idr.exchange(false, std::memory_order_acq_rel)) {
				idr_ioctl_sent = false;
				self.want_idr.store(true, std::memory_order_relaxed);
			}
			bool queue_overrun = false;
			{
				std::lock_guard<std::mutex> lock(self.mu);
				if (self.stop.load(std::memory_order_relaxed))
					break;
				/* Never propagate a slow consumer back into the vendor VENC.
				 * Once its stream buffers fill, VPSS fills the VENC input waitq
				 * and the worker cannot recover.  In particular, waiting here for
				 * the consumer used to stop GetStream for 50 ms and directly cause
				 * "VENC waitq is full".  Drop the stale userspace chain immediately,
				 * drain through a fresh IDR, and resume with decodable output. */
				if (self.queue.size() >= kReaderQueueMax) {
					clear_reader_queue(self);
					self.want_idr.store(true, std::memory_order_relaxed);
					queue_overrun = true;
				}
			}
			if (queue_overrun) {
				/* The ioctl runs only here, between GetStream calls.  Issue it once
				 * for this overrun instead of freezing until the next regular GOP;
				 * idr_ioctl_sent prevents repeats while that IDR is pending. */
				idr_ioctl_sent = false;
				refresh_bound_hw_latency(&g_runtime.h26x_encoders[ch]);
			}
			const uint32_t rc_mask = self.pending_rc_mask.exchange(
				0, std::memory_order_acq_rel);
			if (rc_mask != 0) {
				const auto &previous = g_runtime.h26x_encoders[ch].cfg;
				const bool timing_changed = (rc_mask & kH26xRcFpsGop) != 0 &&
					(self.pending_output_fps.load(std::memory_order_relaxed) != previous.output_fps ||
					 self.pending_gop.load(std::memory_order_relaxed) != previous.gop);
				/* Bitrate/QP changes preserve the reference chain. Forcing an IDR
				 * for each ABR step creates repeated large bursts on a weak link. */
				if (apply_h26x_rate_control(
					    ch,
					    self.pending_output_fps.load(std::memory_order_relaxed),
					    self.pending_gop.load(std::memory_order_relaxed),
					    self.pending_bitrate_kbps.load(std::memory_order_relaxed),
					    self.pending_initial_qp.load(std::memory_order_relaxed),
					    self.pending_min_qp.load(std::memory_order_relaxed),
					    self.pending_max_qp.load(std::memory_order_relaxed),
					    self.pending_frame_skip.load(std::memory_order_relaxed),
					    self.pending_adaptive_compression.load(std::memory_order_relaxed),
					    rc_mask) == 0 && timing_changed)
					self.want_idr.store(true, std::memory_order_relaxed);
			}
			if (!self.want_idr.load(std::memory_order_relaxed))
				idr_ioctl_sent = false;
			else if (!idr_ioctl_sent) {
				if (CVI_VENC_RequestIDR(ch, CVI_TRUE) != CVI_SUCCESS)
					printf("OneKVM: reader IDR request failed on ch %d\n", ch);
				else
					idr_ioctl_sent = true;
			}
            }
			if (scratch.capacity() == 0)
				scratch = take_reader_buffer(self);
            const int got = g_runtime.h26x_encoders[ch].bound_to_vi
                ? read_vi_direct_packet(ch, scratch)
                : read_h26x_packet_into(ch, scratch);
			const uint64_t encoded_ns = reader_now_ns();
			if (got < 0) {
                {
                    std::lock_guard<std::mutex> lock(self.mu);
                    clear_reader_queue(self);
                }
                self.read_error.store(got, std::memory_order_release);
                self.want_idr.store(true, std::memory_order_relaxed);
                idr_ioctl_sent = false;
                notify_h26x_reader(self);
                usleep(5000);
                continue;
            }
            if (got == 0) {
				std::unique_lock<std::mutex> lock(self.mu);
				self.cv.wait_for(lock, std::chrono::milliseconds(5), [&] {
					return self.stop.load(std::memory_order_relaxed);
				});
				continue;
			}
			self.last_drain_ns.store(reader_now_ns(), std::memory_order_release);
			self.cv.notify_all();
			if (self.discard.load(std::memory_order_acquire))
				continue;
			const bool h265 =
				g_runtime.h26x_encoders[ch].codec == H26xCodec::H265;
			parameter_sets.update(
				scratch.data(), static_cast<std::size_t>(got), h265);
			const bool key = h265
				? annexb_has_h265_irap(
					scratch.data(), static_cast<std::size_t>(got))
				: annexb_has_idr(
					scratch.data(), static_cast<std::size_t>(got));
			if (self.last_packet_ns.load(std::memory_order_relaxed) == 0)
				printf("OneKVM: VENC reader got first %d-byte AU on ch %d\n",
					got, ch);
            // Keep parameter sets above, but never publish a broken P chain.
            if (self.want_idr.load(std::memory_order_relaxed) && !key)
                continue;
            self.read_error.store(0, std::memory_order_release);
			H26xQueuedPacket packet;
			packet.key_frame = key;
			packet.encoded_ns = encoded_ns;
			if (key && parameter_sets.needs_parameter_prefix(
					scratch.data(), static_cast<std::size_t>(got), h265)) {
				packet.data = parameter_sets.augment_keyframe(
					scratch.data(), static_cast<std::size_t>(got), h265);
			} else {
				packet.data = std::move(scratch);
			}
			bool overflow = false;
			{
				std::lock_guard<std::mutex> lock(self.mu);
				if (self.queue.size() >= kReaderQueueMax) {
					overflow = true;
					recycle_reader_buffer(self, std::move(packet.data));
				} else {
					self.queue.push_back(std::move(packet));
					if (key) {
						self.want_idr.store(false, std::memory_order_relaxed);
                        // Complete this request now: an RC update can request
                        // the next IDR before another loop observes want=false.
                        idr_ioctl_sent = false;
                    }
					self.last_packet_ns.store(reader_now_ns(),
						std::memory_order_relaxed);
					notify_h26x_reader(self);
				}
			}
			if (overflow) {
				self.want_idr.store(true, std::memory_order_relaxed);
				/* The consumer may drain one AU before the next loop, so the
				 * queue-overrun check at the top is not guaranteed to run. Keep
				 * the request armed here; otherwise we can wait for the natural
				 * GOP after already discarding the dependent P-frame chain. */
				idr_ioctl_sent = false;
			}
            } catch (const std::bad_alloc &) {
                {
                    std::lock_guard<std::mutex> lock(self.mu);
                    clear_reader_queue(self);
                }
                self.read_error.store(-ENOMEM, std::memory_order_release);
                self.want_idr.store(true, std::memory_order_relaxed);
                idr_ioctl_sent = false;
                notify_h26x_reader(self);
                usleep(5000);
            }
		}
		} catch (const std::bad_alloc &) {
			self.read_error.store(-ENOMEM, std::memory_order_release);
			notify_h26x_reader(self);
		}
        if (g_runtime.h26x_encoders[ch].bound_to_vi)
            (void)release_direct_vi_frame(self);
		self.running.store(false, std::memory_order_release);
	});
	} catch (const std::system_error &) {
		reader.running.store(false, std::memory_order_release);
		reader.read_error.store(-EAGAIN, std::memory_order_release);
		notify_h26x_reader(reader);
	} catch (const std::bad_alloc &) {
		reader.running.store(false, std::memory_order_release);
		reader.read_error.store(-ENOMEM, std::memory_order_release);
		notify_h26x_reader(reader);
	}
    return reader.read_error.load(std::memory_order_acquire);
}

void stop_h26x_reader(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return;
	H26xReader &reader = g_readers[ch];
	reader.stop.store(true, std::memory_order_relaxed);
	notify_h26x_reader(reader);
	std::lock_guard<std::mutex> join_lock(reader.join_mu);
	if (!reader.thread.joinable())
		return;
	if (reader.thread.get_id() == std::this_thread::get_id()) {
		/* Reader teardown is an MMF control-plane operation.  Do not detach and
		 * leak a worker if a future caller violates that ownership rule; a later
		 * external stop can still join this completed thread. */
		std::fprintf(stderr,
			"OneKVM: refusing to detach VENC reader %d from itself\n", ch);
		return;
	}
	reader.thread.join();
}

int begin_idle_h26x_drain(int capture_channel, int *encoder_channel)
{
	if (encoder_channel == nullptr || capture_channel < 0 ||
		capture_channel >= MMF_VI_MAX_CHN)
		return -1;
	*encoder_channel = -1;
	int match = -1;
	for (int ch = 0; ch < MMF_VENC_MAX_CHN; ++ch) {
		const H26xEncoderState &info = g_runtime.h26x_encoders[ch];
		if (!info.initialized || !info.bound_to_capture ||
			info.capture_channel != capture_channel)
			continue;
		if (match >= 0)
			return -1;
		match = ch;
	}
	if (match < 0)
		return 0;
	H26xReader &reader = g_readers[match];
	if (!reader.running.load(std::memory_order_acquire)) {
		reader.read_error.store(0, std::memory_order_release);
        if (start_h26x_reader(match, false) != 0)
            return -1;
		if (!reader.running.load(std::memory_order_acquire))
			return -1;
	}
	reader.discard.store(true, std::memory_order_release);
	notify_h26x_reader(reader);
	*encoder_channel = match;
	return 0;
}

int finish_idle_h26x_drain(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN ||
		!g_runtime.h26x_encoders[ch].initialized)
		return -1;
	H26xEncoderState &info = g_runtime.h26x_encoders[ch];
	if (!info.bound_to_capture)
		return -1;
	H26xReader &reader = g_readers[ch];
	if (pause_vpss_channel(info.capture_channel) != 0) {
		/* The temporary reader must remain the drain owner while the producer is
		 * still live. Arm reconnect recovery because start() will see it running. */
		h26x_reader_force_idr(ch);
		return -1;
	}
	if (pause_vi_dma() != 0) {
		h26x_reader_force_idr(ch);
		return -1;
	}
	{
		std::lock_guard<std::mutex> lock(reader.mu);
		clear_reader_queue(reader);
	}
	if (reader.read_error.load(std::memory_order_acquire) != 0) {
		/* The source is paused, so a failed vendor dequeue cannot grow further. */
		reader.want_idr.store(true, std::memory_order_relaxed);
		return -1;
	}
	/* Do not join here. A final WAVE4 input may remain after VPSS DisableChn,
	 * and vendor GetStream can then hold the reader inside the codec lock even
	 * though its fd poll was bounded. Keeping the sole reader alive drains that
	 * late access unit without a second GetStream caller or blocking snapshot. */
	notify_h26x_reader(reader);
	return 0;
}

int take_ready_h26x_into(int ch, std::vector<uint8_t> *dst, bool *key_frame,
                         uint64_t *encoded_ns)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return -1;
	H26xReader &reader = g_readers[ch];
	std::lock_guard<std::mutex> lock(reader.mu);
	if (reader.queue.empty())
		return reader.read_error.load(std::memory_order_acquire);
	H26xQueuedPacket packet = std::move(reader.queue.front());
	reader.queue.pop_front();
	const int size = static_cast<int>(packet.data.size());
	if (encoded_ns != nullptr)
		*encoded_ns = packet.encoded_ns;
	if (key_frame != nullptr)
		*key_frame = packet.key_frame;
	if (dst != nullptr) {
		recycle_reader_buffer(reader, std::move(*dst));
		*dst = std::move(packet.data);
	} else {
		recycle_reader_buffer(reader, std::move(packet.data));
	}
	/* Dequeue does not create readiness; producer/control paths notify. */
	return size;
}

std::shared_ptr<onekvm::EncodedPacketPool> h26x_packet_pool(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return {};
	return g_readers[ch].packet_pool;
}

int take_ready_h26x_packet(int ch, uint8_t *dst, int capacity, bool *key_frame)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || dst == nullptr || capacity <= 0)
		return -1;
	H26xReader &reader = g_readers[ch];
	std::lock_guard<std::mutex> lock(reader.mu);
	if (reader.queue.empty())
		return reader.read_error.load(std::memory_order_acquire);
	H26xQueuedPacket &front = reader.queue.front();
	if (static_cast<int>(front.data.size()) > capacity)
		return -2;
	std::memcpy(dst, front.data.data(), front.data.size());
	const int size = static_cast<int>(front.data.size());
	if (key_frame != nullptr)
		*key_frame = front.key_frame;
	recycle_reader_buffer(reader, std::move(front.data));
	reader.queue.pop_front();
	/* Dequeue does not create readiness; producer/control paths notify. */
	return size;
}

bool wait_ready_h26x_packet(int ch, int timeout_ms)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN || timeout_ms < 0)
		return false;
	H26xReader &reader = g_readers[ch];
	const auto deadline = std::chrono::steady_clock::now() +
		std::chrono::milliseconds(timeout_ms);
	for (;;) {
		{
			std::lock_guard<std::mutex> lock(reader.mu);
			if (!reader.queue.empty())
				return true;
			if (reader.stop.load(std::memory_order_relaxed) ||
                reader.read_error.load(std::memory_order_acquire) != 0)
				return false;
		}
		const int fd = reader.ready_event_fd.load(std::memory_order_acquire);
		if (fd >= 0) {
			/* Drain notifications observed before the queue check, then check the
			 * queue again. A producer racing either check leaves the fd readable. */
			uint64_t value;
			ssize_t consumed;
			do {
				consumed = read(fd, &value, sizeof(value));
			} while (consumed == static_cast<ssize_t>(sizeof(value)) ||
				(consumed < 0 && errno == EINTR));
			{
				std::lock_guard<std::mutex> lock(reader.mu);
				if (!reader.queue.empty())
					return true;
				if (reader.stop.load(std::memory_order_relaxed) ||
                    reader.read_error.load(std::memory_order_acquire) != 0)
					return false;
			}
		}
		const auto now = std::chrono::steady_clock::now();
		if (now >= deadline)
			return false;
		if (fd < 0) {
			/* Compatibility fallback for kernels/processes where eventfd could
			 * not be created. */
			auto pause = deadline - now;
			const auto interval = std::chrono::milliseconds(1);
			if (pause > interval)
				pause = interval;
			std::this_thread::sleep_for(pause);
			continue;
		}
		const auto remaining_us = std::chrono::duration_cast<
			std::chrono::microseconds>(deadline - now).count();
		const int poll_ms = static_cast<int>((remaining_us + 999) / 1000);
		struct pollfd pfd = {fd, POLLIN, 0};
		int result;
		do {
			result = poll(&pfd, 1, poll_ms);
		} while (result < 0 && errno == EINTR);
		if (result == 0)
			return false;
		if (result < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
			return false;
	}
}

uint64_t h26x_last_encode_ns(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return 0;
	return __atomic_load_n(&g_runtime.h26x_encoders[ch].last_encode_ns, __ATOMIC_RELAXED);
}

void refresh_h26x_hw_latency(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return;
	refresh_bound_hw_latency(&g_runtime.h26x_encoders[ch]);
}

uint64_t h26x_last_capture_ns(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return 0;
	return __atomic_load_n(&g_runtime.h26x_encoders[ch].last_capture_ns, __ATOMIC_RELAXED);
}

uint32_t h26x_last_enc_fps(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return 0;
	return __atomic_load_n(&g_runtime.h26x_encoders[ch].last_enc_fps, __ATOMIC_RELAXED);
}

uint64_t h26x_reader_last_packet_ns(int ch)
{
	if (ch < 0 || ch >= MMF_VENC_MAX_CHN)
		return 0;
	return g_readers[ch].last_packet_ns.load(std::memory_order_relaxed);
}

} // namespace onekvm::mmf
