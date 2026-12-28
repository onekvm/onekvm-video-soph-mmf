#pragma once

#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include <dirent.h>
#include <limits.h>
#include <sys/time.h>
#include <sys/param.h>
#include "math.h"
#include <inttypes.h>

#include <fcntl.h>		/* low-level i/o */
#include <sys/ioctl.h>
#include <linux/cvi_vc_drv_ioctl.h>
#include "cvi_buffer.h"
#include "cvi_ae_comm.h"
#include "cvi_awb_comm.h"
#include "cvi_comm_isp.h"
#include "cvi_comm_sns.h"
#include "cvi_ae.h"
#include "cvi_awb.h"
#include "cvi_isp.h"
#include "cvi_sns_ctrl.h"
#include "cvi_sys.h"
#include "sample_comm.h"
#include "mmf.hpp"

namespace onekvm::mmf {

#define MMF_VI_MAX_CHN 			2		// manually limit the max channel number of vi
#define MMF_VENC_MAX_CHN		4
#define MMF_VENC_INTERNAL_PACKS	64
#define MMF_VENC_STREAM_BUF_SIZE	(1024 * 1024)
#define MMF_VI_MAP_CACHE_SIZE	4

/* VPSS u32Depth only counts completed frames queued inside the channel.  It
 * does not account for a frame borrowed by userspace/VENC or the block that
 * the VPSS worker is filling.  The low-latency path has at most one borrowed
 * frame because source_read rejects a second read until source_release. */
#define MMF_VPSS_LOW_LATENCY_DEPTH	1
#define MMF_VPSS_BORROWED_BLOCKS	1
#define MMF_VPSS_PRODUCER_BLOCKS	1

/* Match kmpp onekvm_setup (PicoKVM VEPU). Quality slider still only
 * changes the bitrate budget; 0 in config means these defaults.
 * I-frame max is 2 below P max (46 vs 48). */
#define MMF_VENC_DEFAULT_INITIAL_QP	22
#define MMF_VENC_DEFAULT_MIN_QP		12
#define MMF_VENC_DEFAULT_MAX_QP		48
#define MMF_VENC_DEFAULT_MIN_I_QP	12
#define MMF_VENC_DEFAULT_MAX_I_QP	46
/* AVBR target = MaxBitRate × motBitRatio × ChangePos.
 * motBitRatio = minPercent + (100 - minPercent) × MotionLv / 255.
 * H.264 Coda on NanoKVM PCIe leaves MotionLv at 0 (picMotionLevel never
 * updates), so this is always still-mode: target = Max × percent × 90%.
 * MaxStillQP 32 locked ~3 Mbps / QP32 regardless of the UI ceiling, so
 * the bitrate slider and window-drag both failed (HwEncTime ~9 ms).
 * 90% tracks the slider like old VBR; 40 is the notes still-quality
 * cap so 10% quality can actually raise QP. Do not set MaxStillQP=1.
 * MotionSensitivity is cvi_enc_rc coring_gain/10 (vendor 100). */
#define MMF_VENC_AVBR_MIN_STILL_PERCENT	90
#define MMF_VENC_AVBR_MAX_STILL_QP	40
#define MMF_VENC_AVBR_MOTION_SENSITIVITY	100
#define MMF_VENC_AVBR_STAT_TIME		1

#define MMF_VB_VI_ID			0

#if VPSS_MAX_PHY_CHN_NUM < MMF_VI_MAX_CHN
#error "VPSS_MAX_PHY_CHN_NUM < MMF_VI_MAX_CHN"
#endif

typedef struct {
	CVI_U64 phy_addr;
	CVI_VOID *vir_addr;
	CVI_U32 size;
} CaptureMapping;

struct H26xEncoderState {
	uint8_t ch;
	H26xCodec codec;
	bool initialized;
	bool packet_pending;
	bool receiver_started;
	bool stream_held;
	bool bound_to_capture;
	bool bound_to_vi;
	bool vi_direct_disabled;
	uint8_t capture_group;
	uint8_t capture_channel;
	int fd;
	VIDEO_FRAME_INFO_S *staging_frame;
	VENC_STREAM_S stream;
	VENC_PACK_S packs[MMF_VENC_INTERNAL_PACKS];
	H26xEncoderConfig cfg;
	RateControl rate_control;
	bool adaptive_intra_qp;
	uint32_t staging_pool_id;
	uint64_t last_submit_ns;
	uint64_t last_encode_ns;
	uint64_t last_capture_ns;
	uint64_t last_hw_sample_ns;
	uint32_t last_enc_fps;
};

struct BufferPool {
	char name[15];
	bool is_used;
	uint32_t pool_id;
	uint32_t size;
	uint32_t max_num;
};

struct RuntimeState {
	int reference_count;
    bool teardown_failed = false;
	bool vi_is_inited;
	bool vi_chn_is_inited[MMF_VI_MAX_CHN];
	bool vi_chn_running[MMF_VI_MAX_CHN];
	bool vi_bound_to_vpss;
	bool vi_dma_running;
	bool vi_chn_attr_valid;
	VI_CHN_ATTR_S vi_chn_attr;
	int vi_chn_pool_id[MMF_VI_MAX_CHN];
	/* Pools are destroyed while their stage is paused and recreated on
	   resume, so idle video holds no VB memory. */
	uint32_t vi_chn_pool_size[MMF_VI_MAX_CHN];
	int vi_chn_pool_blocks[MMF_VI_MAX_CHN];
	SIZE_S vi_size;
    int vi_common_buffers = 2;
	/* VI raw frames come from this private pool instead of a common pool,
	   which could only be freed by tearing down SYS/VB. */
	int vi_pool_id = -1;
	uint32_t vi_pool_blk_size;
	VIDEO_FRAME_INFO_S *vpss_user_frame[2];
	int vpss_user_pool_id = -1;
	int vpss_user_index;
	const uint8_t *vpss_user_nv21_source = nullptr;
	uint8_t vpss_user_prepared_mask = 0;
	VIDEO_FRAME_INFO_S vi_frame[MMF_VI_MAX_CHN];
    bool capture_frame_held[MMF_VI_MAX_CHN]{};
    bool capture_release_pending[MMF_VI_MAX_CHN]{};
	CaptureMapping vi_mappings[MMF_VI_MAX_CHN][MMF_VI_MAP_CACHE_SIZE];
	uint8_t vi_map_next[MMF_VI_MAX_CHN];
	VB_CONFIG_S vb_conf;

	bool jpeg_initialized;
    bool jpeg_cleanup_pending = false;
	bool jpeg_frame_pending;
	bool jpeg_stream_held;
    // Physical VPSS frame retained until JPEG completes or is destroyed.
    int jpeg_capture_channel = -1;
    bool jpeg_capture_owned = false;
	VENC_STREAM_S jpeg_stream;
	VENC_PACK_S jpeg_packs[MMF_VENC_INTERNAL_PACKS];
	int jpeg_width;
	int jpeg_height;
	int jpeg_pixel_format;
	int jpeg_quality;
	VIDEO_FRAME_INFO_S *jpeg_staging_frame;
	int jpeg_staging_pool_id;

	H26xEncoderState h26x_encoders[MMF_VENC_MAX_CHN];
	bool h26x_encoder_active;

	BufferPool vb_pool[VB_MAX_COMM_POOLS];
};

struct CaptureOptions {
	bool mirror[MMF_VI_MAX_CHN];
	bool flip[MMF_VI_MAX_CHN];
};

#define MMF_INTERNAL __attribute__((visibility("hidden")))

extern MMF_INTERNAL RuntimeState g_runtime;
extern MMF_INTERNAL CaptureOptions g_capture_options;

MMF_INTERNAL int _create_vb_pool(
    const char *name, uint32_t size, uint32_t max_num);
MMF_INTERNAL int _destroy_vb_pool(uint32_t pool_id);
MMF_INTERNAL int attach_vi_pool(uint32_t minimum_size = 0);
MMF_INTERNAL void release_vi_pool(void);
MMF_INTERNAL void forget_vi_pool(void);
MMF_INTERNAL CVI_U32 frame_buffer_size(const VIDEO_FRAME_S *frame);
MMF_INTERNAL VIDEO_FRAME_INFO_S *allocate_frame(
    int id, SIZE_S size, PIXEL_FORMAT_E format);
MMF_INTERNAL CVI_S32 free_frame(VIDEO_FRAME_INFO_S *frame);
MMF_INTERNAL CVI_S32 _mmf_vpss_deinit(VPSS_GRP group, VPSS_CHN channel);
MMF_INTERNAL CVI_S32 destroy_vpss_group(VPSS_GRP group);
MMF_INTERNAL CVI_S32 _mmf_vpss_init(VPSS_GRP group, VPSS_CHN channel,
    SIZE_S input_size, SIZE_S output_size, PIXEL_FORMAT_E input_format,
    PIXEL_FORMAT_E output_format, int fps, int depth, bool mirror, bool flip,
    int fit);
MMF_INTERNAL VIDEO_FRAME_INFO_S *find_capture_frame(
    uint8_t *data, int width, int height, int format);

} // namespace onekvm::mmf
