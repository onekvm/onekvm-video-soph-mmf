#include "onekvm_video_backend_internal.hpp"
#include "h264_annexb.hpp"
#include <cstdlib>

#pragma GCC visibility push(hidden)
namespace onekvm::video_backend {

int codec_type(uint32_t codec) {
    switch (codec) {
    case ONEKVM_VIDEO_CODEC_AUTO:
    case ONEKVM_VIDEO_CODEC_H264:
        return 2;
    case ONEKVM_VIDEO_CODEC_H265:
        return 1;
    case ONEKVM_VIDEO_CODEC_MJPEG:
        return 0;
    default:
        return -1;
    }
}

uint32_t public_codec(int type) {
    if (type == 0) return ONEKVM_VIDEO_CODEC_MJPEG;
    if (type == 1) return ONEKVM_VIDEO_CODEC_H265;
    return ONEKVM_VIDEO_CODEC_H264;
}

namespace {
std::atomic<uint64_t> g_next_allocation_id{1};
Encoder *g_encoder_owners[kLastVENCChannel + 1]{};
uint64_t g_encoder_owner_generations[kLastVENCChannel + 1]{};

uint64_t next_allocation_id() {
    uint64_t id = g_next_allocation_id.load(std::memory_order_relaxed);
    while (id != UINT64_MAX) {
        if (g_next_allocation_id.compare_exchange_weak(
                id, id + 1, std::memory_order_relaxed,
                std::memory_order_relaxed))
            return id;
    }
    return 0;
}

void fill_allocation(const Encoder *encoder,
                     onekvm_video_encoder_allocation_v1 *allocation) {
    allocation->allocation_id = encoder->allocation_id;
    allocation->codec = public_codec(encoder->codec_type);
    allocation->input_mode = encoder->allocation_input_mode;
    allocation->purpose = encoder->allocation_purpose;
    allocation->width = encoder->allocation_width;
    allocation->height = encoder->allocation_height;
    allocation->pixel_format = encoder->allocation_pixel_format;
    allocation->flags = 0;
}
} // namespace

bool has_managed_encoder() {
    const auto generation = g_mmf_generation.load(std::memory_order_acquire);
    for (int ch = 0; ch <= kLastVENCChannel; ++ch) {
        if (g_encoder_owner_generations[ch] == generation && g_encoder_owners[ch] &&
            g_encoder_owners[ch]->managed_allocation)
            return true;
    }
    return false;
}

int jpeg_quality(double quality) {
    if (quality <= 0) return 80;
    quality = std::min(quality, 1.0);
    return 55 + static_cast<int>(quality * 35);
}

int bitrate(int width, int height, double quality, int fps = 0) {
    if (quality <= 0) quality = 1.0;
    quality = std::min(quality, 1.0);
    /* NanoKVM's highest H.264 quality preset is 5 Mbps.  OneKVM's maximum
       quality doubles that ceiling for sharper text and motion at 1080p60. */
    /* Cast before multiplying: 1920 * 1080 * 10000 exceeds signed int32 and
       previously wrapped before division, silently falling through to the
       100 kbps safety floor. */
    const int64_t base = static_cast<int64_t>(width) * height * 10000 /
                         (static_cast<int64_t>(1920) * 1080);
    const int output_fps = mmf::clamp_output_fps(fps, width, height);
    const double fps_scale = output_fps > mmf::kDefaultInputFps
        ? static_cast<double>(output_fps) / mmf::kDefaultInputFps
        : 1.0;
    return std::max(100, static_cast<int>(static_cast<double>(base) * quality * fps_scale));
}

static int normalized_output_fps(int fps, int width = 0, int height = 0,
                                 const Source *source = nullptr)
{
    if (source == nullptr)
        return mmf::clamp_output_fps(fps, width, height);
    const uint64_t packed = source->cached_input_size.load(std::memory_order_acquire);
    const int input_fps = source->cached_input_fps.load(std::memory_order_relaxed);
    if (input_fps > 0)
        fps = std::min(fps > 0 ? fps : input_fps, input_fps);
    return mmf::clamp_pipeline_fps(fps, static_cast<int>(packed >> 32),
        static_cast<int>(packed & 0xffffffffu), width, height);
}

static int normalized_gop(int gop, int fps)
{
    if (gop > 0)
        return gop;
    return mmf::default_gop_frames(fps);
}

int close_encoder(Encoder *encoder) {
    if (!encoder->initialized) {
        return 0;
    }
    MmfControlLock global_lock;
    const bool live = encoder->mmf_generation ==
        g_mmf_generation.load(std::memory_order_acquire);
    if (live && encoder->packet_borrowed && encoder->codec_type != 0) {
        mmf::release_h26x_packet(encoder->channel);
        encoder->packet_borrowed = false;
    }
    /* Do not detach a live VPSS producer here. close_h26x_encoder() owns the
       complete teardown: it joins the reader, wakes the parked scaler, then
       performs the two StopRecvFrame calls around UnBind. Splitting that
       sequence across this wrapper can strand the vendor bind worker. */
    if (live) {
        if (encoder->codec_type == 0) {
            if (mmf::close_jpeg_encoder(encoder->channel) != 0)
                return -1;
        } else if (const int ret = mmf::close_h26x_encoder(encoder->channel);
                   ret != 0) {
            std::fprintf(stderr, "OneKVM: VENC %d teardown incomplete (%d)\n",
                         encoder->channel, ret);
        }
    }
    if (encoder->channel >= 0 && encoder->channel <= kLastVENCChannel &&
        g_encoder_owners[encoder->channel] == encoder) {
        g_encoder_owners[encoder->channel] = nullptr;
        g_encoder_owner_generations[encoder->channel] = 0;
    }
    encoder->initialized = false;
    encoder->color_info.store(0, std::memory_order_release);
    encoder->channel = -1;
    encoder->width = 0;
    encoder->height = 0;
    encoder->output_fps = 0;
    encoder->frame_pending = false;
    encoder->source_bound = false;
    encoder->placeholder_frames = false;
    encoder->placeholder_need_key = false;
    encoder->placeholder_idr_tries = 0;
    encoder->placeholder_logged = false;
    encoder->placeholder_due_ns = 0;
    encoder->packet_borrowed = false;
    encoder->pending_pts_ns = 0;
    encoder->prepared_size = 0;
    encoder->prepared_pts_ns = 0;
    encoder->bound_since_ns = 0;
    encoder->mmf_generation = 0;
    encoder->bound_source = nullptr;
    encoder->reset_source = nullptr;
    return 0;
}

void invalidate_stale_encoder(Encoder *encoder) {
    if (!encoder->initialized || encoder->mmf_generation ==
        g_mmf_generation.load(std::memory_order_acquire))
        return;
    {
        std::lock_guard<std::recursive_mutex> global_lock(g_mmf_mutex);
        if (encoder->channel >= 0 && encoder->channel <= kLastVENCChannel &&
            g_encoder_owners[encoder->channel] == encoder) {
            g_encoder_owners[encoder->channel] = nullptr;
            g_encoder_owner_generations[encoder->channel] = 0;
        }
    }
    encoder->initialized = false;
    encoder->channel = -1;
    encoder->width = 0;
    encoder->height = 0;
    encoder->output_fps = 0;
    encoder->source_bound = false;
    encoder->placeholder_frames = false;
    encoder->placeholder_need_key = false;
    encoder->placeholder_idr_tries = 0;
    encoder->placeholder_logged = false;
    encoder->placeholder_due_ns = 0;
    encoder->request_keyframe = true;
    encoder->frame_pending = false;
    encoder->packet_borrowed = false;
    encoder->pending_pts_ns = 0;
    encoder->prepared_size = 0;
    encoder->prepared_pts_ns = 0;
    encoder->bound_since_ns = 0;
    encoder->mmf_generation = 0;
    encoder->reset_source = nullptr;
}

void recover_encoder_after_stream_error(Encoder *encoder) {
    /* GetStream can consume and release a malformed/oversized access unit
       before reporting an error. Reusing the old frame_pending flag then
       deadlocks the software state: no old unit exists, but no new frame is
       submitted either. Recreate the channel on the next call and force a
       clean decoder reference chain. Preserve the desired source binding so
       the bound path can reconnect itself. */
    Source *bound_source = encoder->bound_source;
    close_encoder(encoder);
    encoder->bound_source = bound_source;
    encoder->request_keyframe = true;
}

int configure_encoder(Encoder *encoder, int width, int height,
                      char *error, uint32_t error_capacity,
                      const Source *source = nullptr) {
    invalidate_stale_encoder(encoder);
    const bool full_range = g_source_full_range.load(std::memory_order_acquire);
    if (encoder->initialized && encoder->width == width && encoder->height == height &&
        (encoder->codec_type == 0 || encoder->full_range == full_range)) {
        return 0;
    }
    if (close_encoder(encoder) != 0) {
        set_error(error, error_capacity, "encoder cleanup is still pending");
        return ONEKVM_VIDEO_RESOURCE_BUSY;
    }
    size_t frame_size = 0;
    if (!nv21_size(width, height, &frame_size)) {
        set_error(error, error_capacity, "invalid encoder frame size %dx%d",
                  width, height);
        return -1;
    }
    (void)frame_size;
    const size_t output_size = encoder->codec_type == 0
        ? kJPEGBufferSize : kVENCBufferSize;
    try {
        /* Allocate before opening a hardware channel so bad_alloc cannot leak
           a channel that has already started its receive worker. */
        encoder->output.resize(output_size);
    } catch (const std::bad_alloc &) {
        set_error(error, error_capacity, "allocate encoder output: out of memory");
        return ONEKVM_VIDEO_RESOURCE_NO_MEMORY;
    }
    int fps = normalized_output_fps(encoder->config.fps, width, height, source);
    // VPSS converts the measured capture cadence before hardware binding.
    // VENC receives that effective rate and must not decimate it again.
    const int venc_input_fps = mmf::venc_src_fps(fps, width, height);
    const int gop = normalized_gop(encoder->config.gop, fps);
    int result = 0;
    int channel = kJPEGChannel;
    {
        MmfControlLock global_lock;
        if (encoder->codec_type == 0) {
            channel = kJPEGChannel;
            const uint64_t generation =
                g_mmf_generation.load(std::memory_order_acquire);
            if (g_encoder_owner_generations[channel] != generation) {
                g_encoder_owners[channel] = nullptr;
                g_encoder_owner_generations[channel] = 0;
            }
            if (g_encoder_owners[channel] != nullptr &&
                g_encoder_owners[channel] != encoder) {
                set_error(error, error_capacity,
                          "MMF JPEG encoder is already allocated");
                return ONEKVM_VIDEO_RESOURCE_BUSY;
            }
            result = mmf::open_jpeg_encoder(channel, width, height, kMMFNV21,
                                      jpeg_quality(encoder->config.quality_factor));
        } else {
            mmf::H26xEncoderConfig config{};
            config.codec = encoder->codec_type == 1
                ? mmf::H26xCodec::H265 : mmf::H26xCodec::H264;
            config.width = width;
            config.height = height;
            config.pixel_format = kMMFNV21;
            config.gop = gop;
            config.input_fps = venc_input_fps;
            config.output_fps = fps;
            config.full_range = full_range;
            config.bitrate_kbps = encoder->config.bitrate_kbps > 0
                ? encoder->config.bitrate_kbps
                : bitrate(width, height, encoder->config.quality_factor, fps);
            config.frame_skip = encoder->config.bitrate_kbps > 0;
            config.adaptive_compression = encoder->adaptive_compression;
            mmf::RateControl rc{};
            rc.initial_qp = encoder->config.initial_qp;
            rc.min_qp = encoder->config.min_qp;
            rc.max_qp = encoder->config.max_qp;
            /* MMF's channel table is authoritative. Try each channel and let
               MMF report EBUSY atomically instead of mirroring occupancy in a
               second bitmap that can become stale while protocol sessions
               overlap during connect/disconnect. */
            result = -ENOSPC;
            for (int candidate = kFirstVENCChannel;
                 candidate <= kLastVENCChannel; ++candidate) {
                result = mmf::open_h26x_encoder(candidate, config, rc);
                if (result == 0) {
                    channel = candidate;
                    break;
                }
                if (result != -EBUSY) break;
            }
            if (result == -EBUSY || result == -ENOSPC) {
                set_error(error, error_capacity,
                          "no free MMF H.26x encoder channel");
                return ONEKVM_VIDEO_RESOURCE_BUSY;
            }
        }
        if (result == 0) {
            encoder->full_range = full_range;
            g_encoder_owners[channel] = encoder;
            g_encoder_owner_generations[channel] =
                g_mmf_generation.load(std::memory_order_acquire);
            // The configured encoder input is 8-bit NV21. Read the VUI range
            // before binding; never probe a live encoder from status.
            const int full = mmf::h26x_full_range(channel);
            const uint32_t range = full < 0 ? ONEKVM_VIDEO_COLOR_RANGE_UNKNOWN
                : full ? ONEKVM_VIDEO_COLOR_RANGE_FULL
                       : ONEKVM_VIDEO_COLOR_RANGE_LIMITED;
            encoder->color_info.store(8u | (range << 8), std::memory_order_release);
        }
    }
    if (result != 0) {
        set_error(error, error_capacity, "initialize MMF encoder failed: %d", result);
        return ONEKVM_VIDEO_RESOURCE_INTERNAL;
    }
    encoder->channel = channel;
    encoder->width = width;
    encoder->height = height;
    encoder->output_fps = fps;
    encoder->initialized = true;
    encoder->mmf_generation = g_mmf_generation.load(std::memory_order_acquire);
    return 0;
}

/* nullptr when valid, otherwise the reason reported to Core. */
const char *encoder_config_error(const onekvm_video_encoder_config_v1 *config) {
    constexpr size_t base_size = offsetof(onekvm_video_encoder_config_v1, bitrate_kbps);
    if (config == nullptr || config->struct_size < base_size)
        return "missing encoder configuration";
    if (codec_type(config->codec) < 0) return "unsupported codec";
    if (!std::isfinite(config->quality_factor) ||
        config->quality_factor < 0 || config->quality_factor > 1)
        return "quality_factor must be 0-1";
    if (config->fps < 0 || config->gop < 0) return "fps and gop must not be negative";
    if (config->struct_size < sizeof(*config)) return nullptr;
    if (config->bitrate_kbps != 0 &&
        (config->bitrate_kbps < 100 || config->bitrate_kbps > 50000))
        return "bitrate_kbps must be 0 or 100-50000";
    if (config->initial_qp < 0 || config->initial_qp > 51 ||
        config->min_qp < 0 || config->min_qp > 51 ||
        config->max_qp < 0 || config->max_qp > 51)
        return "QP values must be 0-51";
    if (config->bitrate_kbps != 0 &&
        (config->initial_qp != 0 || config->min_qp != 0 || config->max_qp != 0))
        return "a manual bitrate_kbps needs initial_qp, min_qp and max_qp set to 0";
    if (config->min_qp != 0 && config->max_qp != 0 && config->min_qp > config->max_qp)
        return "min_qp must not exceed max_qp";
    return nullptr;
}

bool valid_encoder_config(const onekvm_video_encoder_config_v1 *config) {
    return encoder_config_error(config) == nullptr;
}

onekvm_video_encoder_config_v1 normalized_encoder_config(
        const onekvm_video_encoder_config_v1 *config) {
    onekvm_video_encoder_config_v1 normalized{};
    const size_t copy_size = std::min<size_t>(config->struct_size, sizeof(normalized));
    std::memcpy(&normalized, config, copy_size);
    normalized.struct_size = sizeof(normalized);
    return normalized;
}

static bool adaptive_compression(const onekvm_video_encoder_config_v1 *config) {
    if (config->codec != ONEKVM_VIDEO_CODEC_H265)
        return false;
    bool requested;
    if (config->struct_size >= sizeof(onekvm_video_encoder_options_v1)) {
        const auto *options = reinterpret_cast<const onekvm_video_encoder_options_v1 *>(config);
        requested = options->adaptive_compression == 1;
    } else {
        const char *opt = std::getenv("ONEKVM_HEVC_ADAPTIVE_INTRA_QP");
        requested = opt && std::strcmp(opt, "1") == 0;
    }
    return requested && mmf::hevc_live_intra_qp_supported();
}

int32_t encoder_create(const onekvm_video_encoder_config_v1 *config, void **result,
                       char *error, uint32_t error_capacity) {
    const char *invalid = encoder_config_error(config);
    if (result == nullptr || invalid != nullptr) {
        set_error(error, error_capacity, "invalid encoder configuration: %s",
                  invalid != nullptr ? invalid : "missing result");
        return -1;
    }
    *result = nullptr;
    Encoder *encoder = new (std::nothrow) Encoder();
    if (encoder == nullptr) {
        set_error(error, error_capacity, "allocate encoder: out of memory");
        return -1;
    }
    encoder->config = normalized_encoder_config(config);
    encoder->adaptive_compression = adaptive_compression(config);
    encoder->codec_type = codec_type(config->codec);
    *result = encoder;
    return 0;
}

int32_t encoder_reset(void *opaque, const onekvm_video_encoder_config_v1 *config,
                      char *error, uint32_t error_capacity) {
    auto *encoder = static_cast<Encoder *>(opaque);
    const char *invalid = encoder_config_error(config);
    if (encoder == nullptr || invalid != nullptr) {
        set_error(error, error_capacity, "invalid encoder reset: %s",
                  invalid != nullptr ? invalid : "missing encoder");
        return -1;
    }
    std::lock_guard<std::mutex> lock(encoder->mutex);
    const auto next = normalized_encoder_config(config);
    const bool adaptive = adaptive_compression(config);
    const int next_codec = codec_type(config->codec);
    if (encoder->managed_allocation && next_codec != encoder->codec_type) {
        set_error(error, error_capacity,
                  "managed encoder codec cannot change after allocation");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    /* Cube cannot close/recreate a live VENC channel from this thread:
       GetStream holds EnterVcodecLock on the reader. FPS/GOP/bitrate/QP
       are posted for that thread. Bound codec changes still fail. */
    if (encoder->initialized && encoder->source_bound &&
        encoder->codec_type != 0 && next_codec != encoder->codec_type) {
        set_error(error, error_capacity,
                  "cannot change bound VENC codec; VPSS would fill waitq");
        return -1;
    }
    if (encoder->initialized && encoder->codec_type == 0 && next_codec == 0) {
        encoder->config = next;
        encoder->adaptive_compression = adaptive;
        encoder->codec_type = next_codec;
        return 0;
    }
    /* ResetVideo unbinds the encoder before resetting the source.  The source
       then owns a new VPSS output geometry, but this encoder still has the old
       VENC dimensions.  A rate-control update cannot change those dimensions,
       so recreate the channel and let the next bind configure its new size. */
    bool source_geometry_changed = false;
    if (encoder->initialized && encoder->codec_type != 0 &&
        encoder->reset_source != nullptr) {
        const auto [source_width, source_height] =
            source_output_size(encoder->reset_source);
        source_geometry_changed = source_width > 0 && source_height > 0 &&
            (source_width != encoder->width || source_height != encoder->height);
    }
    /* The VUI range is fixed when the channel is created. */
    const bool source_range_changed = encoder->initialized &&
        encoder->codec_type != 0 &&
        encoder->full_range != g_source_full_range.load(std::memory_order_acquire);
    if (source_geometry_changed || source_range_changed) {
        if (close_encoder(encoder) != 0) {
            set_error(error, error_capacity, "encoder cleanup is still pending");
            return ONEKVM_VIDEO_RESOURCE_BUSY;
        }
        encoder->config = next;
        encoder->adaptive_compression = adaptive;
        encoder->codec_type = next_codec;
        encoder->request_keyframe = true;
        encoder->output.clear();
        return 0;
    }
    if (encoder->initialized && encoder->codec_type != 0 &&
        encoder->codec_type == next_codec && encoder->channel >= 0 &&
        encoder->width > 0 && encoder->height > 0) {
        Source *source = encoder->reset_source;
        std::unique_lock<std::mutex> source_lock;
        if (source != nullptr)
            source_lock = std::unique_lock<std::mutex>(source->mutex);
        const int fps = normalized_output_fps(
            next.fps, encoder->width, encoder->height, source);
        // Core applies FPS changes through encoder_reset without resetting the
        // source. Keep VPSS conversion and its watcher target in sync too.
        if (source != nullptr && source->initialized && source->config.fps != next.fps) {
            MmfControlLock control;
            if (mmf::update_capture_frame_rate(source->channel, fps,
                    std::max(1, source->cached_input_fps.load(std::memory_order_relaxed))) != 0) {
                set_error(error, error_capacity, "update VPSS frame rate failed");
                return -1;
            }
            source->config.fps = next.fps;
        }
        const int gop = normalized_gop(next.gop, fps);
        const int bitrate_kbps = next.bitrate_kbps > 0
            ? next.bitrate_kbps
            : bitrate(encoder->width, encoder->height, next.quality_factor, fps);
        if (mmf::set_h26x_rate_control(
                encoder->channel, fps, gop, bitrate_kbps,
                next.initial_qp, next.min_qp, next.max_qp,
                next.bitrate_kbps > 0, adaptive) != 0) {
            set_error(error, error_capacity,
                      "queue VENC rate control failed");
            return -1;
        }
        encoder->config = next;
        encoder->adaptive_compression = adaptive;
        encoder->output_fps = fps;
        encoder->codec_type = next_codec;
        return 0;
    }
    if (close_encoder(encoder) != 0) {
        set_error(error, error_capacity, "encoder cleanup is still pending");
        return ONEKVM_VIDEO_RESOURCE_BUSY;
    }
    encoder->config = next;
    encoder->adaptive_compression = adaptive;
    encoder->codec_type = next_codec;
    encoder->request_keyframe = false;
    encoder->output.clear();
    encoder->jpeg_packet_size = 0;
    encoder->jpeg_output_pool.reset();
    return 0;
}

size_t complete_jpeg_size(const uint8_t *data, size_t size) {
    if (size < 4 || data[0] != 0xff || data[1] != 0xd8) {
        return 0;
    }
    for (size_t index = size - 1; index > 2; --index) {
        if (data[index - 1] == 0xff && data[index] == 0xd9) {
            return index + 1;
        }
    }
    return 0;
}

int drain_venc_packet(Encoder *encoder, const uint8_t **output_data,
                      uint64_t *output_pts_ns, bool *key_frame,
                      uint64_t *encoded_ns = nullptr) {
    /* VENC pack addresses must not cross the ABI: RTP/sendmmsg outlive
       ReleaseStream. The reader already copied out of the driver into a
       recycled vector; move that buffer here instead of memcpy again. */
    const int result = mmf::take_ready_h26x_into(
        encoder->channel, &encoder->output, key_frame, encoded_ns);
    if (result < 0) {
        recover_encoder_after_stream_error(encoder);
        return result;
    }
    if (result == 0) {
        return result;
    }
    encoder->packet_borrowed = false;
    *output_data = encoder->output.data();
    *output_pts_ns = encoder->pending_pts_ns;
    encoder->frame_pending = false;
    encoder->pending_pts_ns = 0;
    return result;
}

int prepare_venc_packet(Encoder *encoder, char *error, uint32_t error_capacity) {
    if (encoder->codec_type == 0 || encoder->prepared_size != 0 ||
        !encoder->frame_pending) {
        return 0;
    }
    const int result = mmf::read_h26x_packet(
        encoder->channel, encoder->output.data(),
        static_cast<int>(encoder->output.size()));
    if (result == 0) {
        set_error(error, error_capacity, "MMF encoded frame was not ready");
        return -1;
    }
    if (result == -2) {
        set_error(error, error_capacity, "encoded frame exceeds %zu bytes",
                  encoder->output.size());
        recover_encoder_after_stream_error(encoder);
        return -1;
    }
    if (result < 0) {
        set_error(error, error_capacity, "prepare MMF encoded frame failed: %d",
                  result);
        recover_encoder_after_stream_error(encoder);
        return -1;
    }
    if (mmf::release_h26x_packet(encoder->channel) != 0) {
        set_error(error, error_capacity, "release prepared MMF frame failed");
        recover_encoder_after_stream_error(encoder);
        return -1;
    }
    encoder->prepared_size = static_cast<size_t>(result);
    encoder->prepared_pts_ns = encoder->pending_pts_ns;
    encoder->frame_pending = false;
    encoder->pending_pts_ns = 0;
    return 0;
}

int32_t encoder_prepare(void *opaque, char *error, uint32_t error_capacity) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr) {
        set_error(error, error_capacity, "encoder is null");
        return -1;
    }
    std::lock_guard<std::mutex> lock(encoder->mutex);
    invalidate_stale_encoder(encoder);
    if (!encoder->initialized || encoder->codec_type == 0) {
        return 0;
    }
    MmfControlLock global_lock;
    return prepare_venc_packet(encoder, error, error_capacity);
}

int bind_encoder_to_source_locked(Encoder *encoder, Source *source,
                                  char *error, uint32_t error_capacity) {
    if (request_capture(source, error, error_capacity) != 0)
        return -1;
    retry_source_frame_release(source);
    if (!source->initialized || source->frame_pending) {
        set_error(error, error_capacity,
                  "bound encoding requires an idle initialized source");
        return -1;
    }
    const auto [width, height] = source_output_size(source);
    if (encoder->managed_allocation &&
        (encoder->allocation_input_mode != ONEKVM_VIDEO_ENCODER_INPUT_BOUND ||
         width != encoder->allocation_width ||
         height != encoder->allocation_height)) {
        set_error(error, error_capacity,
                  "source does not match managed bound encoder allocation");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    const int configure_result = configure_encoder(
        encoder, width, height, error, error_capacity, source);
    if (configure_result != 0)
        return configure_result;
    /* JPEG is a logical bound stream rather than a SYS_Bind producer.  Keep
       the JPEG VENC alive, borrow the depth-1 VPSS output in
       encoder_read_packet(), and return a complete hardware JPEG for every
       read.  This lets a persistent MJPEG consumer coexist with the primary
       VPSS->H.26x binding without sending H.26x through the manual path. */
    if (encoder->codec_type == 0) {
        encoder->source_bound = true;
        encoder->bound_source = source;
        encoder->reset_source = source;
        ensure_hdmi_watch(source);
        return 0;
    }
    /* Core binds every iteration. Placeholder keeps VPSS→VENC bound and
       only switches the VPSS input to user frames. */
    if (encoder->placeholder_frames && encoder->bound_source == source) {
        ensure_hdmi_watch(source);
        return 0;
    }
    if (encoder->source_bound && encoder->bound_source == source &&
        !source->capture_startup.placeholder()) {
        ensure_hdmi_watch(source);
        return 0;
    }

    MmfControlLock global_lock;
    const int result = mmf::bind_h26x_to_capture(encoder->channel, 0, source->channel);
    if (result != 0) {
        set_error(error, error_capacity, "bind VPSS directly to VENC failed: %d", result);
        return -1;
    }
    encoder->source_bound = true;
    encoder->bound_source = source;
    encoder->reset_source = source;
    source->capture_live.store(true, std::memory_order_relaxed);
    encoder->frame_pending = false;
    encoder->prepared_size = 0;
    encoder->prepared_pts_ns = 0;
    encoder->bound_since_ns = monotonic_ns();
    source->capture_startup.begin(encoder->bound_since_ns);
    if (source->awaiting_hdmi_timing.load(std::memory_order_relaxed)) {
        source->bound_resume_packets = 0;
        source->bound_resume_first_ns = 0;
        source->bound_resume_need_key = false;
    }
    /* cached_signal starts at -1. The 1080p watcher probes LT6911 at 1 Hz
       whenever it is not 1; that 80ee access stalls CSI during the first-AU
       wait. Assume live until VENC actually goes stale — except on the PCIe
       640/720x480 bootstrap, where skipping I2C leaves WebRTC locked to a
       640 SPS until the placeholder path finally probes HDMI. */
    if (!source->awaiting_hdmi_timing.load(std::memory_order_relaxed) &&
        source->cached_signal.load(std::memory_order_relaxed) < 1 &&
        !onekvm::is_pcie_bootstrap_resolution(
            source->input_resolution.current()))
        source->cached_signal.store(1, std::memory_order_relaxed);
    ensure_hdmi_watch(source);
    return 0;
}

int32_t encoder_bind_source(void *encoder_opaque, void *source_opaque,
                            char *error, uint32_t error_capacity) {
    auto *encoder = static_cast<Encoder *>(encoder_opaque);
    auto *source = static_cast<Source *>(source_opaque);
    if (encoder == nullptr || source == nullptr) {
        set_error(error, error_capacity, "encoder or source is null");
        return -1;
    }
    std::lock_guard<std::mutex> encoder_lock(encoder->mutex);
    std::lock_guard<std::mutex> source_lock(source->mutex);
    return bind_encoder_to_source_locked(encoder, source, error, error_capacity);
}

int32_t fill_bound_empty_packet(Encoder *encoder, onekvm_video_packet_v1 *packet);
int32_t fill_bound_live_packet(Encoder *encoder, Source *source,
                               onekvm_video_packet_v1 *packet,
                               const uint8_t *output_data, int result,
                               bool key_frame, bool mark_hdmi, uint64_t encoded_ns);

bool placeholder_au_usable(const Encoder *encoder, const uint8_t *data,
                           int size, bool key_frame, int *sps_width,
                           int *sps_height) {
    if (sps_width != nullptr)
        *sps_width = 0;
    if (sps_height != nullptr)
        *sps_height = 0;
    if (encoder == nullptr || data == nullptr || size <= 0)
        return false;
    if (encoder->placeholder_need_key && !key_frame)
        return false;
    if (encoder->codec_type != 2)
        return true;
    int parsed_w = 0;
    int parsed_h = 0;
    if (!annexb_h264_sps_size(data, static_cast<std::size_t>(size),
                              &parsed_w, &parsed_h))
        return !key_frame && !encoder->placeholder_need_key;
    if (sps_width != nullptr)
        *sps_width = parsed_w;
    if (sps_height != nullptr)
        *sps_height = parsed_h;
    const int want_w = encoder->width > 0
        ? encoder->width : mmf::vpss_input_width();
    const int want_h = encoder->height > 0
        ? encoder->height : mmf::vpss_input_height();
    return annexb_h264_geometry_matches(parsed_w, parsed_h, want_w, want_h);
}

static uint64_t placeholder_interval_ns(const Encoder *encoder) {
    const int fps = encoder->output_fps > 0
        ? encoder->output_fps : mmf::kDefaultInputFps;
    return 1000000000ull / static_cast<uint64_t>(fps);
}

int encode_bound_placeholder(Encoder *encoder, Source *source,
                             onekvm_video_packet_v1 *packet,
                             char *error, uint32_t error_capacity) {
    const bool entering = !encoder->placeholder_frames;
    encoder->placeholder_frames = true;
    if (entering) {
        source->awaiting_hdmi_timing.store(true, std::memory_order_relaxed);
        source->hdmi_resume_candidate = {};
        source->hdmi_resume_samples = 0;
        source->bound_resume_packets = 0;
        source->bound_resume_first_ns = 0;
        source->bound_resume_need_key = false;
        encoder->placeholder_need_key = true;
        encoder->placeholder_idr_tries = 0;
        encoder->placeholder_logged = false;
        /* 1080p watcher skips LT6911 while cached_signal==1. Mark missing
           so it can rearm CSI after a real HDMI loss. A new live episode
           may half-rate lock again, so forget the previous CSI rearm. */
        source->cached_signal.store(0, std::memory_order_relaxed);
        source->csi_half_rate_rearmed = false;
        source->csi_half_rate_samples = 0;
        source->last_half_rate_check_ns = 0;
    }
    if (encoder->channel < 0 || !encoder->initialized || !encoder->source_bound) {
        set_error(error, error_capacity, "placeholder requires a bound VENC channel");
        return -1;
    }
    int width = mmf::vpss_input_width();
    int height = mmf::vpss_input_height();
    if (width <= 0 || height <= 0) {
        width = encoder->width;
        height = encoder->height;
    }
    /* VPSS accepts frames at its input size. Preserve the artwork's output
       proportions when the no-signal receiver probes a different size. */
    const uint64_t previous_device = source->no_signal_device;
    const uint64_t previous_inode = source->no_signal_inode;
    const int64_t previous_mtime_sec = source->no_signal_mtime_sec;
    const int64_t previous_mtime_nsec = source->no_signal_mtime_nsec;
    if (ensure_no_signal_nv21(source, width, height, error, error_capacity,
                              encoder->width, encoder->height) != 0)
        return -1;
    const bool artwork_changed = source->no_signal_device != previous_device ||
        source->no_signal_inode != previous_inode ||
        source->no_signal_mtime_sec != previous_mtime_sec ||
        source->no_signal_mtime_nsec != previous_mtime_nsec;
    if (artwork_changed)
        encoder->placeholder_need_key = true;
    {
        /* Keep the cadence; start over after a gap (new episode, stall). */
        const uint64_t now = monotonic_ns();
        const uint64_t interval = placeholder_interval_ns(encoder);
        const uint64_t due = encoder->placeholder_due_ns;
        encoder->placeholder_due_ns =
            due != 0 && now >= due && now - due < interval
            ? due + interval : now + interval;
    }
    {
        MmfControlLock global_lock;
        if (mmf::h26x_bound_to_vi(encoder->channel) &&
            mmf::rebind_h26x_to_vpss(encoder->channel) != 0) {
            set_error(error, error_capacity,
                      "rebind VENC to VPSS for placeholder failed");
            encoder->placeholder_frames = false;
            return -1;
        }
        if (mmf::capture_use_user_frames() != 0) {
            set_error(error, error_capacity,
                      "unbind VI from VPSS for placeholder failed");
            encoder->placeholder_frames = false;
            return -1;
        }
        source->capture_startup.park();
        if (source->channel >= 0)
            (void)mmf::resume_vpss_channel(source->channel);
        const int push = mmf::submit_vpss_nv21(
            source->no_signal_frame.data(), width, height, artwork_changed);
        if (push != 0) {
            set_error(error, error_capacity,
                      "submit no-signal frame to VPSS failed: %d", push);
            return -1;
        }
    }
    /* StartRecvFrame already ran during the live-grace window. WAVE4 then
       encodes the still as P/skip, and the reader coalesces RequestIDR while
       last_packet_ns is still 0. Force the ioctl from the reader thread. */
    if (encoder->placeholder_need_key &&
        (entering || encoder->placeholder_idr_tries % 15u == 0)) {
        const int ch = encoder->channel;
        if (entering) {
            (void)mmf::wait_ready_h26x_packet(ch, 80);
            if (encoder->output.size() < kVENCBufferSize)
                encoder->output.resize(kVENCBufferSize);
            bool unused_key = false;
            while (mmf::take_ready_h26x_into(ch, nullptr, &unused_key) > 0) {
            }
        }
        mmf::h26x_reader_force_idr(ch);
        MmfControlLock submit_lock;
        (void)mmf::submit_vpss_nv21(
            source->no_signal_frame.data(), width, height);
    }
    if (encoder->placeholder_need_key)
        encoder->placeholder_idr_tries++;
    const uint8_t *output_data = nullptr;
    uint64_t output_pts_ns = 0;
    uint64_t encoded_ns = 0;
    bool key_frame = false;
    int result = drain_venc_packet(
        encoder, &output_data, &output_pts_ns, &key_frame, &encoded_ns);
    if (result == 0) {
        (void)mmf::wait_ready_h26x_packet(encoder->channel, 80);
        result = drain_venc_packet(
            encoder, &output_data, &output_pts_ns, &key_frame, &encoded_ns);
    }
    if (result < 0) {
        set_error(error, error_capacity,
                  "read placeholder VENC packet failed: %d", result);
        return -1;
    }
    if (result == 0)
        return fill_bound_empty_packet(encoder, packet);
    int sps_w = 0;
    int sps_h = 0;
    if (!placeholder_au_usable(
            encoder, output_data, result, key_frame, &sps_w, &sps_h)) {
        if (encoder->placeholder_idr_tries <= 2) {
            std::fprintf(stderr,
                         "OneKVM: drop placeholder AU %d bytes key=%d sps=%dx%d want=%dx%d\n",
                         result, key_frame ? 1 : 0, sps_w, sps_h,
                         encoder->width, encoder->height);
        }
        return fill_bound_empty_packet(encoder, packet);
    }
    if (key_frame) {
        encoder->placeholder_need_key = false;
        encoder->placeholder_idr_tries = 0;
    }
    if (!encoder->placeholder_logged) {
        std::fprintf(stderr,
                     "OneKVM: placeholder AU %d bytes key=%d sps=%dx%d\n",
                     result, key_frame ? 1 : 0, sps_w, sps_h);
        encoder->placeholder_logged = true;
    }
    return fill_bound_live_packet(
        encoder, source, packet, output_data, result, key_frame, false, encoded_ns);
}

int32_t fill_bound_live_packet(Encoder *encoder, Source *source,
                               onekvm_video_packet_v1 *packet,
                               const uint8_t *output_data, int result,
                               bool key_frame, bool mark_hdmi, uint64_t encoded_ns) {
    if (mark_hdmi) {
        source->capture_startup.confirm();
        source->early_blank_samples = 0;
        source->last_frame_ns.store(monotonic_ns(), std::memory_order_relaxed);
        /* A real encoded frame completes the previous recovery. Keep the
           cooldown only while HDMI is still missing; otherwise the next
           independent mode change waits behind the old reset. */
        source->last_recovery = {};
        /* A live AU is enough to keep the decoder fed. Do not read
           /proc/cvitek/vi here: that dump stalls the 60 fps path. HDMI
           loss is detected when VENC goes stale, not per packet. */
        const int previous_signal = source->cached_signal.exchange(
            1, std::memory_order_relaxed);
        if (previous_signal != 1) {
            /* A proven live AU begins a new HDMI episode. The watcher skips
               I2C while live, so it cannot clear the one-reset-per-loss
               latch from a nonblank timing sample. */
            source->hdmi_blank_rearm_samples = 0;
            source->hdmi_blank_rearm_attempted = false;
            source->hdmi_blank_reset_count = 0;
            source->hdmi_waiting_for_signal = false;
        }
        source->failures = 0;
    }
    packet->data = output_data;
    packet->data_size = static_cast<uint64_t>(result);
    packet->codec = public_codec(encoder->codec_type);
    packet->key_frame = key_frame ? 1 : 0;
    packet->pts_ns = encoded_ns;
    if (packet->struct_size >= offsetof(onekvm_video_packet_v1, duration_ns) +
            sizeof(packet->duration_ns)) {
        const int fps = normalized_output_fps(
            encoder->config.fps, encoder->width, encoder->height, source);
        packet->duration_ns = 1000000000ull / static_cast<uint64_t>(fps);
    }
    encoder->last_encode_ns.store(mmf::h26x_last_encode_ns(encoder->channel),
                                 std::memory_order_relaxed);
    uint64_t capture_ns = mmf::h26x_last_capture_ns(encoder->channel);
    if (capture_ns == 0 && source != nullptr)
        capture_ns = source->last_capture_ns.load(std::memory_order_relaxed);
    if (capture_ns > 0) {
        encoder->last_capture_ns.store(capture_ns, std::memory_order_relaxed);
        if (source != nullptr)
            source->last_capture_ns.store(capture_ns, std::memory_order_relaxed);
    }
    return 0;
}

int32_t fill_bound_empty_packet(Encoder *encoder, onekvm_video_packet_v1 *packet) {
    packet->data = nullptr;
    packet->data_size = 0;
    packet->codec = public_codec(encoder->codec_type);
    packet->key_frame = 0;
    packet->pts_ns = monotonic_ns();
    return 0;
}

bool bound_packet_is_live(Encoder *encoder, Source *source, bool key_frame) {
    if (source->awaiting_hdmi_timing.load(std::memory_order_relaxed)) {
        const uint64_t now = monotonic_ns();
        const uint64_t last = mmf::h26x_reader_last_packet_ns(encoder->channel);
        if (last < encoder->bound_since_ns)
            return false;
        if (source->bound_resume_packets == 0)
            source->bound_resume_first_ns = now;
        if (++source->bound_resume_packets < 3 ||
            now - source->bound_resume_first_ns < 30000000ull)
            return false;
        /* A single stale AU can survive VI reopen. Several newly produced
           AUs prove capture has resumed; start the decoder on a fresh IDR. */
        source->awaiting_hdmi_timing.store(false, std::memory_order_relaxed);
        source->cached_signal.store(1, std::memory_order_relaxed);
        /* This path marks the stream live before fill_bound_live_packet(),
           so its previous_signal check cannot clear the blank-recovery
           latch. A later mode change needs a new blank-recovery episode. */
        source->hdmi_blank_rearm_samples = 0;
        source->hdmi_blank_rearm_attempted = false;
        source->hdmi_blank_reset_count = 0;
        source->hdmi_waiting_for_signal = false;
        source->bound_resume_need_key = true;
        mmf::h26x_reader_force_idr(encoder->channel);
        std::fprintf(stderr, "OneKVM: bound HDMI frames confirmed\n");
        return false;
    }
    if (source->bound_resume_need_key) {
        if (!key_frame)
            return false;
        source->bound_resume_need_key = false;
    }
    return true;
}

int32_t encoder_read_packet(void *opaque, onekvm_video_packet_v1 *packet,
                            char *error, uint32_t error_capacity) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr || packet == nullptr ||
        packet->struct_size < ONEKVM_VIDEO_PACKET_V1_BASE_SIZE) {
        set_error(error, error_capacity, "invalid bound encoder read");
        return -1;
    }
    std::unique_lock<std::mutex> lock(encoder->mutex);
    Source *source = encoder->bound_source;
    if (source == nullptr) {
        set_error(error, error_capacity, "encoder is not bound to a source");
        return -1;
    }
    std::unique_lock<std::mutex> source_lock(source->mutex);
    if (request_capture(source, error, error_capacity) != 0)
        return -1;
    invalidate_stale_encoder(encoder);
    if (encoder->codec_type == 0) {
        std::lock_guard<std::recursive_mutex> transaction(g_mmf_transaction_mutex);
        retry_source_frame_release(source);
        if (!source->initialized || source->frame_pending) {
            set_error(error, error_capacity, "JPEG source unavailable or frame already borrowed");
            return ONEKVM_VIDEO_RESOURCE_BUSY;
        }
        const auto [width, height] = source_output_size(source);
        if (!encoder->initialized || !encoder->source_bound ||
            encoder->width != width || encoder->height != height) {
            const int configure_result = configure_encoder(
                encoder, width, height, error, error_capacity, source);
            if (configure_result != 0)
                return configure_result;
            encoder->source_bound = true;
            encoder->bound_source = source;
            encoder->reset_source = source;
        }

        packet->data = nullptr;
        packet->data_size = 0;
        packet->codec = ONEKVM_VIDEO_CODEC_MJPEG;
        packet->key_frame = 1;
        packet->pts_ns = monotonic_ns();
        if (source->out_of_range.load(std::memory_order_relaxed) ||
            source->cached_signal.load(std::memory_order_relaxed) == 0)
            return 0;

        encoder->jpeg_packet_size = 0;
        try {
            if (!encoder->jpeg_output_pool)
                encoder->jpeg_output_pool =
                    std::make_shared<onekvm::PacketBufferPool>(kJPEGBufferSize);
            if (encoder->output.size() != kJPEGBufferSize)
                encoder->output = encoder->jpeg_output_pool->take();
        } catch (const std::bad_alloc &) {
            set_error(error, error_capacity, "allocate JPEG output: out of memory");
            return ONEKVM_VIDEO_RESOURCE_NO_MEMORY;
        }
        int frame_width = 0;
        int frame_height = 0;
        int frame_format = 0;
        int jpeg_size = 0;
        const int capture_channel = source->channel;
        {
            MmfControlLock control;
            if (mmf::resume_vi_dma() != 0 || mmf::resume_vpss_channel(capture_channel) != 0)
                return 0;
        }
        // The transaction keeps source/channel/VB alive while controls wait.
        // Completion must not reacquire source: a control may hold it awaiting us.
        source_lock.unlock();
        const uint64_t capture_start_ns = monotonic_ns();
        {
            const int capture_result = mmf::read_capture_frame_for_encoder_timeout(
                capture_channel, &frame_width,
                &frame_height, &frame_format, 100);
            if (capture_result != 0)
                return 0;

            const uint64_t capture_ns = monotonic_ns() - capture_start_ns;
            if (capture_ns < 1000000000ull) {
                source->last_capture_ns.store(
                    capture_ns, std::memory_order_relaxed);
                encoder->last_capture_ns.store(
                    capture_ns, std::memory_order_relaxed);
            }
            packet->pts_ns = monotonic_ns();
            if (frame_width == width && frame_height == height &&
                frame_format == kMMFNV21) {
                const uint64_t encode_start_ns = monotonic_ns();
                const int submit_result = mmf::submit_jpeg_capture_frame_timeout(
                    encoder->channel, capture_channel,
                    jpeg_quality(encoder->config.quality_factor), 250);
                if (submit_result == 0) {
                    jpeg_size = mmf::read_jpeg_packet_timeout(
                        encoder->channel, encoder->output.data(),
                        static_cast<int>(encoder->output.size()), 250);
                    if (jpeg_size > 0) {
                        if (mmf::release_jpeg_packet(encoder->channel) != 0)
                            jpeg_size = -1;
                        const uint64_t encode_ns = monotonic_ns() - encode_start_ns;
                        if (encode_ns < 1000000000ull)
                            encoder->last_encode_ns.store(
                                encode_ns, std::memory_order_relaxed);
                    }
                } else {
                    jpeg_size = -1;
                }
            } else {
                jpeg_size = -1;
            }
            if (jpeg_size >= 0)
                mmf::release_capture_frame(capture_channel);
        }
        if (jpeg_size < 0) {
            /* A timed-out JPEG leaves the vendor channel with a pending frame.
               Recreate it on the next read instead of returning EBUSY forever. */
            // Destroy pending hardware work before returning its physical input.
            if (mmf::close_jpeg_encoder(encoder->channel) != 0) {
                set_error(error, error_capacity, "JPEG cleanup failed; input frame retained");
                return -1;
            }
            close_encoder(encoder);
            encoder->bound_source = source;
            encoder->reset_source = source;
            set_error(error, error_capacity, "read bound MMF JPEG frame failed");
            return -1;
        }
        if (jpeg_size == 0)
            return 0;
        encoder->jpeg_packet_size = static_cast<size_t>(jpeg_size);
        packet->data = encoder->output.data();
        packet->data_size = static_cast<uint64_t>(jpeg_size);
        source->last_frame_ns.store(packet->pts_ns, std::memory_order_relaxed);
        int unknown_signal = -1;
        source->cached_signal.compare_exchange_strong(
            unknown_signal, 1, std::memory_order_relaxed);
        return 0;
    }
    if (!encoder->initialized ||
        (!encoder->source_bound && !encoder->placeholder_frames)) {
        if (bind_encoder_to_source_locked(encoder, source, error, error_capacity) != 0)
            return -1;
        encoder->request_keyframe = true;
    }
    if (mmf::h26x_vi_direct_failed(encoder->channel)) {
        MmfControlLock control;
        if (mmf::rebind_h26x_to_vpss(encoder->channel) != 0) {
            set_error(error, error_capacity, "VI-direct fallback could not release its input");
            return -1;
        }
        encoder->bound_since_ns = monotonic_ns();
        source->capture_startup.begin(encoder->bound_since_ns);
    }
    const int effective_fps = normalized_output_fps(
        encoder->config.fps, encoder->width, encoder->height, source);
    if (effective_fps != encoder->output_fps) {
        const auto &config = encoder->config;
        const int bitrate_kbps = config.bitrate_kbps > 0 ? config.bitrate_kbps
            : bitrate(encoder->width, encoder->height, config.quality_factor, effective_fps);
        if (mmf::set_h26x_rate_control(encoder->channel, effective_fps,
                normalized_gop(config.gop, effective_fps), bitrate_kbps,
                config.initial_qp, config.min_qp, config.max_qp,
                config.bitrate_kbps > 0, encoder->adaptive_compression) != 0) {
            set_error(error, error_capacity, "queue input cadence update failed");
            return -1;
        }
        encoder->output_fps = effective_fps;
    }
    const uint8_t *output_data = nullptr;
    uint64_t output_pts_ns = monotonic_ns();
    uint64_t encoded_ns = 0;
    int result = 0;
    {
        if (encoder->packet_borrowed) {
            std::lock_guard<std::recursive_mutex> global_lock(g_mmf_mutex);
            if (mmf::release_h26x_packet(encoder->channel) != 0) {
                set_error(error, error_capacity, "release previous bound packet failed");
                return -1;
            }
            encoder->packet_borrowed = false;
        }
    }
    if (!encoder->placeholder_frames) {
        const int rebuilt = maybe_rearm_csi_half_rate(
            encoder, source, error, error_capacity);
        if (rebuilt != 0) {
            encoder->placeholder_frames = false;
            invalidate_stale_encoder(encoder);
            return -1;
        }
    }
    {
        if (encoder->request_keyframe) {
            /* Only mark the reader. CVI_VENC_RequestIDR shares the channel
               ioctl lock with GetStream and must stay off the video loop. */
            encoder->prepared_size = 0;
            encoder->prepared_pts_ns = 0;
            encoder->request_keyframe = false;
            if (encoder->placeholder_frames) {
                encoder->placeholder_need_key = true;
                encoder->placeholder_idr_tries = 0;
                encoder->placeholder_logged = false;
                mmf::h26x_reader_force_idr(encoder->channel);
            } else {
                mmf::h26x_reader_want_idr(encoder->channel);
            }
        }
        if (encoder->prepared_size != 0) {
            result = static_cast<int>(encoder->prepared_size);
            output_data = encoder->output.data();
            output_pts_ns = encoder->prepared_pts_ns;
            encoder->prepared_size = 0;
            encoder->prepared_pts_ns = 0;
        }
    }
    bool key_frame = false;
    /* Never fopen /proc/cvitek/vi on the bound packet path. That dump stalls
       the video thread (~1 s) and collapses Core to 1 FPS while VENC stays 60. */
    bool missing_signal =
        source->out_of_range.load(std::memory_order_relaxed) ||
        source->cached_signal.load(std::memory_order_relaxed) == 0;
    /* Do not take_ready before the placeholder path. The reader queue holds
       one AU: popping it here then draining again in encode_bound_placeholder
       drops the still. Live HDMI still drains first so we can return it. */
    if (!encoder->placeholder_frames) {
        if (result == 0 && output_data == nullptr)
            result = drain_venc_packet(
                encoder, &output_data, &output_pts_ns, &key_frame, &encoded_ns);
        if (result < 0) {
            set_error(error, error_capacity, "read bound MMF frame failed: %d", result);
            return -1;
        }
        /* A drained AU is live video. Do not throw it away because the HDMI
           watcher has not yet published cached_signal, and do not read
           /proc/cvitek/vi on this path. */
        if (result > 0 && bound_packet_is_live(encoder, source, key_frame))
            return fill_bound_live_packet(
                encoder, source, packet, output_data, result, key_frame, true, encoded_ns);
        if (result > 0)
            return fill_bound_empty_packet(encoder, packet);

        const uint64_t last_live = mmf::h26x_reader_last_packet_ns(encoder->channel);
        const uint64_t now = monotonic_ns();
        /* last_live==0 means the reader has not delivered a unit yet, not that
           HDMI is gone. A recent live AU also suppresses the artwork: the VI
           FrameRate field stays 0 for the first second, and inserting a canned
           IDR between live P frames breaks the decoder. Exclusive VI needs a
           longer first-AU window: 1.5 s plus a VI-fps rebuild probes 80ee and
           freezes CSI. */
        const uint64_t live_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                kVencLiveRecentWindow).count());
        /* cached_signal starts at unknown/no-signal and the HDMI watcher may
           not publish its first sample before Core opens WebRTC.  Do not tear
           down a newly bound producer merely because the VENC worker has not
           emitted its first AU yet.  Unbinding with its first VPSS frames
           still queued and immediately calling SendFrame creates a vendor
           lock inversion (venc-handler waits for EnterVcodecLock while the
           caller waits for the VPU timelock), permanently pinning the VPSS
           VB pool. */
        const bool awaiting_first_au = source->capture_startup.waiting(now);
        const bool live_recent = last_live >= encoder->bound_since_ns &&
            last_live != 0 &&
            now >= last_live && now - last_live <= live_ns;
        const bool venc_stale = last_live != 0 &&
            now > last_live && now - last_live > live_ns;
        /* PCIe mode changes leave both LT6911 timing counters blank before
           the old 1.5 s VENC grace expires. Two silent reads let recovery
           start sooner, while a merely busy encoder keeps the full grace. */
        const uint64_t early_probe_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                kPcieBlankProbeDelay).count());
        if (!awaiting_first_au && !missing_signal &&
            last_live != 0 && now > last_live &&
            now - last_live >= early_probe_ns &&
            pcie_hdmi_blank_after_stall(source)) {
            source->cached_signal.store(0, std::memory_order_relaxed);
            missing_signal = true;
        }

        /* Between live access units the queue is often empty. The old path
           read /proc/cvitek/vi and slept 10 ms while holding both mutexes,
           which dropped Enc/actual_fps into the 30-50 range. Wait on the
           reader and leave HDMI rebuilds to the watcher. */
        const bool awaiting_resume_packets =
            source->awaiting_hdmi_timing.load(std::memory_order_relaxed) &&
            source->bound_resume_packets > 0 &&
            source->bound_resume_first_ns != 0 &&
            now - source->bound_resume_first_ns < 500000000ull;
        if (awaiting_first_au || (!missing_signal && live_recent) ||
            awaiting_resume_packets) {
            const int ch = encoder->channel;
            source_lock.unlock();
            lock.unlock();
            (void)mmf::wait_ready_h26x_packet(ch, 40);
            lock.lock();
            source = encoder->bound_source;
            if (source == nullptr || encoder->codec_type == 0) {
                set_error(error, error_capacity, "encoder is not bound to a source");
                return -1;
            }
            source_lock = std::unique_lock<std::mutex>(source->mutex);
            invalidate_stale_encoder(encoder);
            if (!encoder->initialized)
                return fill_bound_empty_packet(encoder, packet);
            result = drain_venc_packet(
                encoder, &output_data, &output_pts_ns, &key_frame, &encoded_ns);
            if (result < 0) {
                set_error(error, error_capacity, "read bound MMF frame failed: %d", result);
                return -1;
            }
            if (result > 0 && bound_packet_is_live(encoder, source, key_frame))
                return fill_bound_live_packet(
                    encoder, source, packet, output_data, result, key_frame,
                    true, encoded_ns);
            return fill_bound_empty_packet(encoder, packet);
        }

        /* Once the first-AU window expires, a stream with no packet has not
           proved the optimistic HDMI-live cache. HEVC VI-direct takes the
           same path as VPSS: try a rebuild, otherwise rebind to VPSS and show
           the no-signal still. Holding VI-direct here waited forever when
           the host had no signal at Core start. */
        if (last_live == 0 && !awaiting_first_au)
            missing_signal = true;

        if (!missing_signal && !venc_stale) {
            source->failures++;
            const int rebuilt = maybe_rebuild_for_hdmi_change(
                source, error, error_capacity);
            if (rebuilt != 0) {
                encoder->placeholder_frames = false;
                invalidate_stale_encoder(encoder);
                return -1;
            }
            const int codec = encoder->codec_type;
            source_lock.unlock();
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            packet->data = nullptr;
            packet->data_size = 0;
            packet->codec = public_codec(codec);
            packet->key_frame = 0;
            packet->pts_ns = monotonic_ns();
            return 0;
        }
    } else if (!missing_signal) {
        source->failures++;
        const int rebuilt = maybe_rebuild_for_hdmi_change(
            source, error, error_capacity);
        if (rebuilt != 0) {
            encoder->placeholder_frames = false;
            invalidate_stale_encoder(encoder);
            return -1;
        }
        encoder->placeholder_frames = false;
        encoder->placeholder_need_key = false;
        encoder->placeholder_idr_tries = 0;
        encoder->placeholder_logged = false;
        encoder->request_keyframe = true;
        {
            MmfControlLock global_lock;
            (void)mmf::resume_vi_dma();
            (void)mmf::bind_h26x_to_capture(encoder->channel, 0, source->channel);
        }
        if (bind_encoder_to_source_locked(
                encoder, source, error, error_capacity) != 0)
            return -1;
        const int codec = encoder->codec_type;
        source_lock.unlock();
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        packet->data = nullptr;
        packet->data_size = 0;
        packet->codec = public_codec(codec);
        packet->key_frame = 0;
        packet->pts_ns = monotonic_ns();
        return 0;
    }

    /* Host mode changes often stop both VI and VENC. Keep VPSS→VENC bound
       and feed the no-signal still into VPSS from userspace (VI unbound).
       Do not CVI_VENC_SendFrame: UnBind does not clear currBindMode and
       deadlocks the VPU. WAVE4 then emits a normal IDR/P stream.
       The still has no capture clock: unpaced, every call submitted another
       copy as soon as VENC returned one (about 100 fps, about 300 fps with
       skipped pictures under a cap), overrunning the rate control's
       per-frame budget and the bitrate cap. Hold it to the output rate. */
    if (encoder->placeholder_frames) {
        const uint64_t now = monotonic_ns();
        if (now < encoder->placeholder_due_ns) {
            const uint64_t wait_ns = std::min(
                encoder->placeholder_due_ns - now,
                placeholder_interval_ns(encoder));
            const int codec = encoder->codec_type;
            source_lock.unlock();
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::nanoseconds(wait_ns));
            packet->data = nullptr;
            packet->data_size = 0;
            packet->codec = public_codec(codec);
            packet->key_frame = 0;
            packet->pts_ns = monotonic_ns();
            return 0;
        }
    }
    source->failures++;
    const int rebuilt = maybe_rebuild_for_hdmi_change(
        source, error, error_capacity);
    if (rebuilt != 0) {
        encoder->placeholder_frames = false;
        {
            MmfControlLock global_lock;
            (void)mmf::resume_vi_dma();
        }
        invalidate_stale_encoder(encoder);
        return -1;
    }
    return encode_bound_placeholder(encoder, source, packet, error, error_capacity);
}

int32_t encoder_latency(void *opaque, onekvm_video_latency_v1 *latency) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr || latency == nullptr ||
        latency->struct_size < sizeof(*latency)) {
        return -1;
    }
    uint64_t capture_ns = encoder->last_capture_ns.load(std::memory_order_relaxed);
    uint64_t encode_ns = encoder->last_encode_ns.load(std::memory_order_relaxed);
    if (encoder->channel >= kFirstVENCChannel) {
        const uint64_t channel_encode = mmf::h26x_last_encode_ns(encoder->channel);
        if (channel_encode > 0)
            encode_ns = channel_encode;
        const uint64_t channel_capture = mmf::h26x_last_capture_ns(encoder->channel);
        if (channel_capture > 0)
            capture_ns = channel_capture;
    }
    latency->capture_ns = capture_ns;
    latency->encode_ns = encode_ns;
    return 0;
}

int32_t encoder_unbind_source(void *opaque, char *error, uint32_t error_capacity) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr) {
        set_error(error, error_capacity, "encoder is null");
        return -1;
    }
    std::lock_guard<std::mutex> lock(encoder->mutex);
    if (encoder->codec_type == 0) {
        /* Core's primary MJPEG encoder is never logically bound; unbinding it
           is the idle signal after the last MJPEG client leaves. A logically
           bound JPEG (VNC) may share capture with a live H.26x stream, so its
           unbind leaves capture running. */
        const bool logical_bound = encoder->source_bound || encoder->bound_source != nullptr;
        encoder->source_bound = false;
        encoder->bound_source = nullptr;
        encoder->reset_source = nullptr;
        if (!logical_bound) {
            MmfControlLock global_lock;
            mmf::park_unbound_vpss_channels();
            (void)mmf::pause_vi_dma();
        }
        return 0;
    }
    if (!encoder->source_bound && encoder->bound_source == nullptr) {
        MmfControlLock global_lock;
        mmf::park_unbound_vpss_channels();
        (void)mmf::pause_vi_dma();
        return 0;
    }
    Source *source = encoder->bound_source;
    /* The watcher may rebuild the shared MMF runtime.  Join it before parking
       or closing VENC so it cannot reopen VI/VPSS in parallel with teardown. */
    stop_hdmi_watch(source);
    std::unique_lock<std::mutex> source_lock;
    if (source)
        source_lock = std::unique_lock<std::mutex>(source->mutex);
    /* Keep the configured channel, VPSS binding, and vendor receive worker
       across reconnects. The userspace reader finishes the current access
       unit and drains late output while parked. Unbinding here leaves WAVE4 input-starved;
       its later final StopRecvFrame can then block forever in the vendor VPU
       lock. Final Stop/Unbind/Destroy ordering belongs to close_h26x_encoder(). */
    const bool live = encoder->initialized && encoder->source_bound &&
        encoder->mmf_generation == g_mmf_generation.load(std::memory_order_acquire);
    MmfControlLock global_lock;
    if (live && mmf::park_h26x_capture(encoder->channel) != 0) {
        set_error(error, error_capacity, "park VPSS/VENC capture failed");
        return -1;
    }
    if (source != nullptr) {
        source->capture_live.store(false, std::memory_order_relaxed);
        if (!source->capture_startup.placeholder())
            source->capture_startup.reset();
        if (source->capture_idle_timeout.count() != 0) {
            source->last_capture_demand = std::chrono::steady_clock::now();
            ensure_hdmi_watch(source);
        }
    }
    encoder->source_bound = false;
    encoder->frame_pending = false;
    encoder->packet_borrowed = false;
    encoder->pending_pts_ns = 0;
    encoder->prepared_size = 0;
    encoder->prepared_pts_ns = 0;
    encoder->bound_since_ns = 0;
    encoder->bound_source = nullptr;
    return 0;
}

int32_t encoder_encode(void *opaque, const onekvm_video_frame_v1 *frame,
                       onekvm_video_packet_v1 *packet,
                       char *error, uint32_t error_capacity) {
    auto *encoder = static_cast<Encoder *>(opaque);
    size_t required_frame_size = 0;
    if (encoder == nullptr || frame == nullptr || packet == nullptr ||
        frame->struct_size < sizeof(*frame) ||
        packet->struct_size < ONEKVM_VIDEO_PACKET_V1_BASE_SIZE ||
        frame->data == nullptr || frame->data_size == 0 ||
        frame->pixel_format != ONEKVM_VIDEO_PIXEL_NV21 ||
        !nv21_size(frame->width, frame->height, &required_frame_size) ||
        frame->data_size < required_frame_size) {
        set_error(error, error_capacity, "invalid encoder frame");
        return -1;
    }
    std::lock_guard<std::mutex> lock(encoder->mutex);
    if (encoder->managed_allocation &&
        (encoder->allocation_input_mode != ONEKVM_VIDEO_ENCODER_INPUT_MANUAL ||
         frame->width != encoder->allocation_width ||
         frame->height != encoder->allocation_height ||
         frame->pixel_format != encoder->allocation_pixel_format)) {
        set_error(error, error_capacity,
                  "frame does not match managed manual encoder allocation");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    const int configure_result = configure_encoder(
        encoder, frame->width, frame->height, error, error_capacity);
    if (configure_result != 0)
        return configure_result;

    int result = 0;
    uint64_t output_pts_ns = frame->pts_ns;
    const uint8_t *output_data = nullptr;
    {
        MmfControlLock global_lock;
        if (encoder->codec_type == 0) {
            /* JPEG uses a borrowed VI/VB frame without copying it. Keep the
               Encode call synchronous so the pipeline cannot return that
               frame to VI before VENC has produced the JPEG bitstream. */
            const uint64_t encode_start_ns = monotonic_ns();
            const int push_result = mmf::submit_jpeg_frame(
                encoder->channel, const_cast<uint8_t *>(frame->data),
                frame->width, frame->height, kMMFNV21,
                jpeg_quality(encoder->config.quality_factor));
            if (push_result != 0) {
                (void)mmf::close_jpeg_encoder(encoder->channel);
                set_error(error, error_capacity, "submit MMF JPEG frame failed: %d",
                          push_result);
                return -1;
            }
            result = mmf::read_jpeg_packet(encoder->channel, encoder->output.data(),
                                          static_cast<int>(encoder->output.size()));
            if (result > 0 && mmf::release_jpeg_packet(encoder->channel) != 0) {
                (void)mmf::close_jpeg_encoder(encoder->channel);
                set_error(error, error_capacity, "release MMF JPEG frame failed");
                return -1;
            }
            if (result <= 0) {
                (void)mmf::close_jpeg_encoder(encoder->channel);
                set_error(error, error_capacity, "read MMF JPEG frame failed");
                return -1;
            }
            if (result > 0) {
                output_data = encoder->output.data();
                const uint64_t encode_ns = monotonic_ns() - encode_start_ns;
                if (encode_ns < 1000000000ull)
                    encoder->last_encode_ns.store(encode_ns, std::memory_order_relaxed);
            }
        } else if (encoder->managed_allocation &&
                   encoder->allocation_input_mode == ONEKVM_VIDEO_ENCODER_INPUT_MANUAL &&
                   encoder->allocation_purpose == ONEKVM_VIDEO_ENCODER_PURPOSE_BACKGROUND) {
            // A recording frame must have a matching completed access unit.
            // The realtime compatibility path below intentionally pipelines
            // frames, which would otherwise lose the final recording frame.
            if (encoder->request_keyframe) {
                if (mmf::request_h26x_idr(encoder->channel) != 0) {
                    set_error(error, error_capacity, "request recording IDR failed");
                    return -1;
                }
                encoder->request_keyframe = false;
            }
            result = mmf::submit_h26x_frame(encoder->channel,
                const_cast<uint8_t *>(frame->data), frame->width, frame->height,
                kMMFNV21);
            if (result == 0) {
                result = mmf::read_manual_h26x_frame(encoder->channel,
                    encoder->output.data(), static_cast<int>(encoder->output.size()), 1000);
            }
            if (result <= 0) {
                set_error(error, error_capacity, "complete recording frame failed: %d", result);
                recover_encoder_after_stream_error(encoder);
                return -1;
            }
            output_data = encoder->output.data();
        } else {
            /* The previous borrowed access unit is valid until this call. A
               v1 caller that does not use encoder_release_packet therefore
               still gets the documented "until next encoder call" lifetime. */
            if (encoder->packet_borrowed) {
                if (mmf::release_h26x_packet(encoder->channel) != 0) {
                    set_error(error, error_capacity, "release previous MMF packet failed");
                    return -1;
                }
                encoder->packet_borrowed = false;
            }
            /* New Core calls encoder_prepare before borrowing this source
               frame. The previous access unit is therefore already copied out
               and its VENC stream released. Keep the old in-call drain as the
               ABI-v1 fallback for callers that do not use the optional tail. */
            bool unused_key = false;
            if (encoder->frame_pending) {
                result = drain_venc_packet(
                    encoder, &output_data, &output_pts_ns, &unused_key);
            } else if (encoder->prepared_size != 0) {
                result = static_cast<int>(encoder->prepared_size);
                output_data = encoder->output.data();
                output_pts_ns = encoder->prepared_pts_ns;
            }
            if (result >= 0 && !encoder->frame_pending) {
                if (encoder->request_keyframe) {
                    if (mmf::request_h26x_idr(encoder->channel) != 0) {
                        if (encoder->packet_borrowed) {
                            mmf::release_h26x_packet(encoder->channel);
                            encoder->packet_borrowed = false;
                        }
                        set_error(error, error_capacity, "request MMF IDR failed");
                        return -1;
                    }
                    encoder->request_keyframe = false;
                }
                const int push_result = mmf::submit_h26x_frame(
                    encoder->channel, const_cast<uint8_t *>(frame->data),
                    frame->width, frame->height, kMMFNV21);
                if (push_result != 0) {
                    if (encoder->packet_borrowed) {
                        mmf::release_h26x_packet(encoder->channel);
                        encoder->packet_borrowed = false;
                    }
                    set_error(error, error_capacity, "submit MMF frame failed: %d",
                              push_result);
                    return -1;
                }
                encoder->frame_pending = true;
                encoder->pending_pts_ns = frame->pts_ns;
            }
        }
    }
    if (result == -2) {
        set_error(error, error_capacity, "encoded frame exceeds %zu bytes", encoder->output.size());
        return -1;
    }
    if (result < 0) {
        set_error(error, error_capacity, "MMF encode failed: %d", result);
        return -1;
    }
    if (result == 0) {
        packet->data = nullptr;
        packet->data_size = 0;
        packet->codec = public_codec(encoder->codec_type);
        packet->key_frame = 0;
        packet->pts_ns = frame->pts_ns;
        return 0;
    }
    size_t size = static_cast<size_t>(result);
    if (encoder->codec_type == 0) {
        size = complete_jpeg_size(encoder->output.data(), size);
        if (size == 0) {
            set_error(error, error_capacity, "incomplete JPEG frame");
            return -1;
        }
    }
    packet->data = output_data != nullptr ? output_data : encoder->output.data();
    packet->data_size = size;
    packet->codec = public_codec(encoder->codec_type);
    packet->key_frame = 0;
    packet->pts_ns = output_pts_ns;
    if (output_data == encoder->output.data()) {
        encoder->prepared_size = 0;
        encoder->prepared_pts_ns = 0;
    }
    return 0;
}

int32_t encoder_set_quality(void *opaque, double quality,
                            char *error, uint32_t error_capacity) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr || !std::isfinite(quality) || quality < 0 || quality > 1) {
        set_error(error, error_capacity, "quality factor must be between 0 and 1");
        return -1;
    }
    std::lock_guard<std::mutex> lock(encoder->mutex);
    // JPEG quality is supplied to every mmf::submit_jpeg_frame call.
    encoder->config.quality_factor = quality;
    if (encoder->codec_type == 0 || !encoder->initialized ||
        encoder->channel < 0 || encoder->width <= 0 || encoder->height <= 0)
        return 0;
    const int fps = normalized_output_fps(
        encoder->config.fps, encoder->width, encoder->height, encoder->reset_source);
    const int gop = normalized_gop(encoder->config.gop, fps);
    const int bitrate_kbps = encoder->config.bitrate_kbps > 0
        ? encoder->config.bitrate_kbps
        : bitrate(encoder->width, encoder->height, quality, fps);
    if (mmf::set_h26x_rate_control(
            encoder->channel, fps, gop, bitrate_kbps,
            encoder->config.initial_qp, encoder->config.min_qp,
            encoder->config.max_qp, encoder->config.bitrate_kbps > 0,
            encoder->adaptive_compression) != 0) {
        set_error(error, error_capacity, "queue VENC quality bitrate failed");
        return -1;
    }
    return 0;
}

int32_t encoder_request_keyframe(void *opaque, char *error, uint32_t error_capacity) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr) {
        set_error(error, error_capacity, "encoder is null");
        return -1;
    }
    std::lock_guard<std::mutex> lock(encoder->mutex);
    if (encoder->codec_type != 0) {
        encoder->request_keyframe = true;
    }
    return 0;
}

uint32_t encoder_codec(void *opaque) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr) return ONEKVM_VIDEO_CODEC_AUTO;
    std::lock_guard<std::mutex> lock(encoder->mutex);
    return public_codec(encoder->codec_type);
}

int32_t encoder_color_info(void *opaque, onekvm_video_color_info_v1 *info) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr || info == nullptr || info->struct_size < sizeof(*info))
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    const uint32_t packed = encoder->color_info.load(std::memory_order_acquire);
    info->struct_size = sizeof(*info);
    info->bit_depth = packed & 0xffu;
    info->color_range = packed >> 8;
    return ONEKVM_VIDEO_RESOURCE_OK;
}

namespace {
struct TakenPacket {
    std::vector<uint8_t> buf;
    std::shared_ptr<onekvm::PacketBufferPool> pool;
    std::shared_ptr<onekvm::EncodedPacketPool> h26x_pool;
};
} // namespace

int32_t encoder_take_packet(void *opaque, uint8_t **data, uint32_t *size, void **owner)
{
    if (data != nullptr)
        *data = nullptr;
    if (size != nullptr)
        *size = 0;
    if (owner != nullptr)
        *owner = nullptr;
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr || data == nullptr || size == nullptr || owner == nullptr)
        return -1;
    std::lock_guard<std::mutex> lock(encoder->mutex);
    if (encoder->output.empty())
        return 0;
    auto *taken = new (std::nothrow) TakenPacket;
    if (taken == nullptr)
        return ONEKVM_VIDEO_RESOURCE_NO_MEMORY;
    const size_t packet_size = encoder->codec_type == 0 && encoder->source_bound
        ? encoder->jpeg_packet_size : encoder->output.size();
    if (packet_size == 0 || packet_size > encoder->output.size()) {
        delete taken;
        return 0;
    }
    taken->pool = encoder->codec_type == 0 && encoder->source_bound
        ? encoder->jpeg_output_pool : nullptr;
    if (encoder->codec_type != 0 && encoder->source_bound)
        taken->h26x_pool = mmf::h26x_packet_pool(encoder->channel);
    taken->buf.swap(encoder->output);
    *data = taken->buf.data();
    *size = static_cast<uint32_t>(packet_size);
    encoder->jpeg_packet_size = 0;
    *owner = taken;
    return 0;
}

void encoder_free_taken_packet(void *owner)
{
    auto *packet = static_cast<TakenPacket *>(owner);
    if (packet != nullptr && packet->pool)
        packet->pool->put(std::move(packet->buf));
    else if (packet != nullptr && packet->h26x_pool)
        packet->h26x_pool->put(std::move(packet->buf));
    delete packet;
}

void encoder_release_packet(void *opaque) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr) return;
    std::lock_guard<std::mutex> lock(encoder->mutex);
    if (!encoder->initialized || encoder->codec_type == 0)
        return;
    if (encoder->source_bound && !encoder->packet_borrowed) {
        if (encoder->mmf_generation != g_mmf_generation.load(std::memory_order_acquire)) {
            encoder->prepared_size = 0;
            encoder->prepared_pts_ns = 0;
        }
        return;
    }
    std::lock_guard<std::recursive_mutex> global_lock(g_mmf_mutex);
    if (encoder->mmf_generation != g_mmf_generation.load(std::memory_order_acquire)) {
        encoder->packet_borrowed = false;
        encoder->prepared_size = 0;
        encoder->prepared_pts_ns = 0;
        return;
    }
    if (encoder->packet_borrowed) {
        if (mmf::release_h26x_packet(encoder->channel) == 0)
            encoder->packet_borrowed = false;
        return;
    }
    /* Bound packets are copied and their VENC stream is released before the
       ABI call returns.  Do not prefetch or collapse queued access units here:
       discarding a P frame and later forwarding a dependent P frame breaks
       the decoder reference chain. */
}

int32_t encoder_resources(onekvm_video_encoder_resources_v1 *resources,
                          char *error, uint32_t error_capacity) {
    if (resources == nullptr || resources->struct_size < sizeof(*resources)) {
        set_error(error, error_capacity, "invalid encoder resources output");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    std::unique_lock<std::mutex> source_lock;
    const auto *source = lock_idle_capture_source(source_lock);
    MmfControlLock global_lock;
    resources->policy_h26x_capacity = 1;
    resources->policy_jpeg_capacity = 1;
    resources->active_h26x = 0;
    for (int channel = kFirstVENCChannel; channel <= kLastVENCChannel; ++channel) {
        if (mmf::h26x_encoder_initialized(channel))
            ++resources->active_h26x;
    }
    resources->active_jpeg = mmf::jpeg_encoder_initialized() ? 1u : 0u;
    resources->hardware_channel_capacity = kLastVENCChannel + 1;
    resources->input_mode_mask = ONEKVM_VIDEO_ENCODER_INPUT_MASK_MANUAL |
        ONEKVM_VIDEO_ENCODER_INPUT_MASK_BOUND;
    resources->purpose_mask = ONEKVM_VIDEO_ENCODER_PURPOSE_MASK_REALTIME |
        ONEKVM_VIDEO_ENCODER_PURPOSE_MASK_BACKGROUND;
    resources->flags = 0;
    if (!mmf::runtime_initialized() && (!source || !source->capture_suspended)) {
        set_error(error, error_capacity, "MMF runtime is not initialized");
        return ONEKVM_VIDEO_RESOURCE_UNINITIALIZED;
    }
    return ONEKVM_VIDEO_RESOURCE_OK;
}

int32_t encoder_allocate(
    const onekvm_video_encoder_allocation_request_v1 *request,
    void **result, onekvm_video_encoder_allocation_v1 *allocation,
    char *error, uint32_t error_capacity) {
    return allocate_capture_encoder(request, result, allocation, error, error_capacity, false);
}

int32_t allocate_capture_encoder(
    const onekvm_video_encoder_allocation_request_v1 *request,
    void **result, onekvm_video_encoder_allocation_v1 *allocation,
    char *error, uint32_t error_capacity, bool capture_locked) {
    if (result == nullptr)
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    *result = nullptr;
    if (request == nullptr || request->struct_size < sizeof(*request) ||
        request->config.struct_size < sizeof(request->config) ||
        allocation == nullptr || allocation->struct_size < sizeof(*allocation) ||
        request->flags != 0 || request->width <= 0 || request->height <= 0 ||
        (request->width & 1) != 0 || (request->height & 1) != 0 ||
        request->pixel_format != ONEKVM_VIDEO_PIXEL_NV21 ||
        (request->input_mode != ONEKVM_VIDEO_ENCODER_INPUT_MANUAL &&
         request->input_mode != ONEKVM_VIDEO_ENCODER_INPUT_BOUND) ||
        (request->purpose != ONEKVM_VIDEO_ENCODER_PURPOSE_REALTIME &&
         request->purpose != ONEKVM_VIDEO_ENCODER_PURPOSE_BACKGROUND) ||
        !valid_encoder_config(&request->config)) {
        set_error(error, error_capacity, "invalid encoder allocation request");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    const int type = codec_type(request->config.codec);

    std::unique_lock<std::mutex> source_lock;
    if (!capture_locked) {
        auto *source = lock_idle_capture_source(source_lock);
        if (source && request_capture(source, error, error_capacity) != 0)
            return ONEKVM_VIDEO_RESOURCE_UNINITIALIZED;
    }
    MmfControlLock global_lock;
    if (!mmf::runtime_initialized()) {
        set_error(error, error_capacity, "MMF runtime is not initialized");
        return ONEKVM_VIDEO_RESOURCE_UNINITIALIZED;
    }
    if (type == 0 && mmf::jpeg_capture_channel() >= 0 &&
        mmf::close_jpeg_encoder(kJPEGChannel) != 0) {
        set_error(error, error_capacity, "JPEG input cleanup is still pending");
        return ONEKVM_VIDEO_RESOURCE_BUSY;
    }
    if ((type == 0 && mmf::jpeg_encoder_initialized()) ||
        (type != 0 && mmf::h26x_encoder_active())) {
        set_error(error, error_capacity, "requested encoder resource is busy");
        return ONEKVM_VIDEO_RESOURCE_BUSY;
    }

    void *opaque = nullptr;
    // This fixed-size member has no tail, irrespective of the supplied size.
    auto base = request->config;
    base.struct_size = sizeof(base);
    int result_code = encoder_create(
        &base, &opaque, error, error_capacity);
    if (result_code != 0)
        return result_code == -1 ? ONEKVM_VIDEO_RESOURCE_NO_MEMORY : result_code;
    auto *encoder = static_cast<Encoder *>(opaque);
    encoder->managed_allocation = true;
    encoder->allocation_id = next_allocation_id();
    if (encoder->allocation_id == 0) {
        set_error(error, error_capacity, "encoder allocation IDs are exhausted");
        encoder_destroy(encoder);
        return ONEKVM_VIDEO_RESOURCE_INTERNAL;
    }
    encoder->allocation_input_mode = request->input_mode;
    encoder->allocation_purpose = request->purpose;
    encoder->allocation_pixel_format = request->pixel_format;
    encoder->allocation_width = request->width;
    encoder->allocation_height = request->height;
    result_code = configure_encoder(
        encoder, request->width, request->height, error, error_capacity);
    if (result_code != 0) {
        encoder_destroy(encoder);
        return result_code;
    }
    fill_allocation(encoder, allocation);
    *result = encoder;
    return ONEKVM_VIDEO_RESOURCE_OK;
}

int32_t encoder_allocation(void *opaque,
                           onekvm_video_encoder_allocation_v1 *allocation,
                           char *error, uint32_t error_capacity) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr || allocation == nullptr ||
        allocation->struct_size < sizeof(*allocation)) {
        set_error(error, error_capacity, "invalid encoder allocation query");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    std::lock_guard<std::mutex> lock(encoder->mutex);
    if (!encoder->managed_allocation) {
        set_error(error, error_capacity, "encoder was not explicitly allocated");
        return ONEKVM_VIDEO_RESOURCE_UNSUPPORTED;
    }
    if (!encoder->initialized || encoder->mmf_generation !=
        g_mmf_generation.load(std::memory_order_acquire)) {
        set_error(error, error_capacity, "encoder allocation is no longer initialized");
        return ONEKVM_VIDEO_RESOURCE_UNINITIALIZED;
    }
    fill_allocation(encoder, allocation);
    return ONEKVM_VIDEO_RESOURCE_OK;
}

void encoder_destroy(void *opaque) {
    auto *encoder = static_cast<Encoder *>(opaque);
    if (encoder == nullptr) return;
    {
        std::lock_guard<std::mutex> lock(encoder->mutex);
        close_encoder(encoder);
        // A failed JPEG cleanup stays quarantined in runtime after this owner
        // is deleted. Never leave the owner table pointing at freed memory.
        MmfControlLock global_lock;
        if (encoder->channel >= 0 && encoder->channel <= kLastVENCChannel &&
            g_encoder_owners[encoder->channel] == encoder) {
            g_encoder_owners[encoder->channel] = nullptr;
            g_encoder_owner_generations[encoder->channel] = 0;
        }
    }
    delete encoder;
}

const onekvm_video_format_v1 kFormats[] = {
    {sizeof(onekvm_video_format_v1), 2880, 1620, 30, ONEKVM_VIDEO_PIXEL_NV21},
    {sizeof(onekvm_video_format_v1), 2560, 1440, 30, ONEKVM_VIDEO_PIXEL_NV21},
    {sizeof(onekvm_video_format_v1), 1920, 1080, 60, ONEKVM_VIDEO_PIXEL_NV21},
    {sizeof(onekvm_video_format_v1), 1280, 720, 60, ONEKVM_VIDEO_PIXEL_NV21},
    {sizeof(onekvm_video_format_v1), 640, 480, 60, ONEKVM_VIDEO_PIXEL_NV21},
};

const onekvm_video_backend_v1 kBackend = {
    sizeof(onekvm_video_backend_v1),
    ONEKVM_VIDEO_BACKEND_ABI_V1,
    "soph-mmf",
    ONEKVM_VIDEO_CODEC_MASK_AUTO | ONEKVM_VIDEO_CODEC_MASK_H264 |
        ONEKVM_VIDEO_CODEC_MASK_H265 | ONEKVM_VIDEO_CODEC_MASK_MJPEG,
    ONEKVM_VIDEO_FEATURE_SIGNAL_PRESENT | ONEKVM_VIDEO_FEATURE_KEYFRAME |
        ONEKVM_VIDEO_FEATURE_BORROWED_PACKET |
        ONEKVM_VIDEO_FEATURE_PREPARE_ENCODE |
        ONEKVM_VIDEO_FEATURE_BOUND_ENCODER |
        ONEKVM_VIDEO_FEATURE_LATENCY |
        ONEKVM_VIDEO_FEATURE_EDID |
        ONEKVM_VIDEO_FEATURE_ENCODER_ALLOCATION |
        ONEKVM_VIDEO_FEATURE_SOURCE_SNAPSHOT |
        ONEKVM_VIDEO_FEATURE_BOUND_ENCODED_TIME |
#ifdef ONEKVM_MMF_VUI_COLOR
        ONEKVM_VIDEO_FEATURE_SOURCE_COLOR_RANGE |
#endif
        ONEKVM_VIDEO_FEATURE_ENCODER_COLOR_INFO,
    kFormats,
    static_cast<uint32_t>(sizeof(kFormats) / sizeof(kFormats[0])),
    source_create,
    source_reset,
    source_read,
    source_release,
    source_signal_present,
    nullptr,
    source_destroy,
    encoder_create,
    encoder_reset,
    encoder_encode,
    encoder_set_quality,
    encoder_request_keyframe,
    encoder_codec,
    encoder_destroy,
    encoder_release_packet,
    encoder_prepare,
    encoder_bind_source,
    encoder_read_packet,
    encoder_unbind_source,
    source_input_format,
    source_latency,
    encoder_latency,
    edid_capabilities,
    edid_get,
    edid_set,
    encoder_resources,
    encoder_allocate,
    encoder_allocation,
    source_snapshot,
    nullptr,
    nullptr,
    encoder_take_packet,
    encoder_free_taken_packet,
    encoder_color_info,
    edid_set_mode,
};


} // namespace onekvm::video_backend
#pragma GCC visibility pop
