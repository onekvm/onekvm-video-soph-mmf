#include "no-signal-image.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <new>
#include <string>
#include <vector>

#include <sys/stat.h>

namespace {

struct FrameSpec {
	const char *name;
	int width;
	int height;
};

constexpr FrameSpec kFrames[] = {
	{"1920x1080", 1920, 1080},
	{"1280x720", 1280, 720},
	{"640x480", 640, 480},
};

std::string cache_root()
{
	const char *env = std::getenv("ONEKVM_NO_SIGNAL_CACHE");
	if (env != nullptr && env[0] != '\0')
		return env;
	return "/data/onekvm/cache/no-signal";
}

const FrameSpec &nearest_frame(int width, int height)
{
	const FrameSpec *best = nullptr;
	int64_t best_score = -1;
	for (const FrameSpec &frame : kFrames) {
		const int64_t dw = static_cast<int64_t>(frame.width) - width;
		const int64_t dh = static_cast<int64_t>(frame.height) - height;
		const int64_t score = dw * dw + dh * dh;
		if (best == nullptr || score < best_score) {
			best = &frame;
			best_score = score;
		}
	}
	return *best;
}

void fill_nv21_black(uint8_t *data, int width, int height)
{
	const std::size_t y = static_cast<std::size_t>(width) *
		static_cast<std::size_t>(height);
	std::memset(data, 16, y);
	std::memset(data + y, 128, y / 2);
}

void letterbox_nv21(const uint8_t *src, int src_w, int src_h,
		    uint8_t *dst, int dst_w, int dst_h, bool stretch = false)
{
	fill_nv21_black(dst, dst_w, dst_h);
	if (src == nullptr || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
		return;

	int fit_w;
	int fit_h;
	if (stretch) {
		fit_w = dst_w;
		fit_h = dst_h;
	} else if (static_cast<int64_t>(src_w) * dst_h <= static_cast<int64_t>(src_h) * dst_w) {
		fit_h = dst_h;
		fit_w = static_cast<int>(static_cast<int64_t>(src_w) * dst_h / src_h);
	} else {
		fit_w = dst_w;
		fit_h = static_cast<int>(static_cast<int64_t>(src_h) * dst_w / src_w);
	}
	fit_w &= ~1;
	fit_h &= ~1;
	if (fit_w < 2 || fit_h < 2)
		return;

	const int x0 = ((dst_w - fit_w) / 2) & ~1;
	const int y0 = ((dst_h - fit_h) / 2) & ~1;
	for (int y = 0; y < fit_h; ++y) {
		const int sy = y * src_h / fit_h;
		uint8_t *drow = dst + static_cast<std::size_t>(y0 + y) * dst_w + x0;
		const uint8_t *srow = src + static_cast<std::size_t>(sy) * src_w;
		for (int x = 0; x < fit_w; ++x)
			drow[x] = srow[x * src_w / fit_w];
	}

	const uint8_t *src_c = src + static_cast<std::size_t>(src_w) * src_h;
	uint8_t *dst_c = dst + static_cast<std::size_t>(dst_w) * dst_h;
	const int fit_cw = fit_w / 2;
	const int fit_ch = fit_h / 2;
	const int cx0 = x0 / 2;
	const int cy0 = y0 / 2;
	for (int y = 0; y < fit_ch; ++y) {
		const int sy = y * (src_h / 2) / fit_ch;
		uint8_t *drow = dst_c + static_cast<std::size_t>(cy0 + y) * dst_w +
			cx0 * 2;
		const uint8_t *srow = src_c + static_cast<std::size_t>(sy) * src_w;
		for (int x = 0; x < fit_cw; ++x) {
			const int sx = x * (src_w / 2) / fit_cw;
			drow[x * 2] = srow[sx * 2];
			drow[x * 2 + 1] = srow[sx * 2 + 1];
		}
	}
}

std::string frame_file(const FrameSpec &frame)
{
	return cache_root() + "/current/" + frame.name + ".nv21";
}

bool load_nv21(const std::string &path, uint8_t *out, std::size_t expect)
{
	std::ifstream input(path, std::ios::binary);
	if (!input)
		return false;
	input.read(reinterpret_cast<char *>(out), static_cast<std::streamsize>(expect));
	return input.gcount() == static_cast<std::streamsize>(expect) &&
		input.peek() == std::char_traits<char>::eof();
}

void render(const FrameSpec &frame, const std::string &path, uint8_t *data,
		std::size_t bytes, int width, int height, bool stretch)
{
	if (frame.width == width && frame.height == height) {
		if (load_nv21(path, data, bytes))
			return;
	} else {
		std::vector<uint8_t> image(static_cast<std::size_t>(frame.width) * frame.height * 3 / 2);
		if (load_nv21(path, image.data(), image.size())) {
			letterbox_nv21(image.data(), frame.width, frame.height, data, width, height, stretch);
			return;
		}
	}
	fill_nv21_black(data, width, height);
}

} // namespace

namespace onekvm::video_backend {

bool nv21_size(int width, int height, std::size_t *size)
{
	if (!size || width <= 0 || height <= 0 || (width & 1) || (height & 1))
		return false;
	const uint64_t pixels = static_cast<uint64_t>(width) * height;
	const uint64_t bytes = pixels + pixels / 2;
	if (bytes > SIZE_MAX || bytes > INT32_MAX)
		return false;
	*size = static_cast<std::size_t>(bytes);
	return true;
}

NoSignalImage::Result NoSignalImage::load(int width, int height, int output_width, int output_height)
{
	std::size_t bytes = 0;
	if (!nv21_size(width, height, &bytes))
		return Result::Error;
	if (output_width <= 0 || output_height <= 0) {
		output_width = width;
		output_height = height;
	}
	try {
		const auto &frame = nearest_frame(output_width, output_height);
		const auto path = frame_file(frame);
		struct stat info {};
		if (stat(path.c_str(), &info) != 0)
			info = {};
		const Key key{width, height, output_width, output_height, info.st_dev, info.st_ino,
				info.st_mtim.tv_sec, info.st_mtim.tv_nsec};
		if (!pixels_.empty() && key == key_)
			return Result::Cached;
		pixels_.resize(bytes);
		render(frame, path, pixels_.data(), bytes, width, height,
			width != output_width || height != output_height);
		key_ = key;
		return Result::Updated;
	} catch (const std::bad_alloc &) {
		release();
		return Result::Error;
	}
}

} // namespace onekvm::video_backend

extern "C" int render_no_signal_nv21_for_output(uint8_t *data, int capacity,
		int width, int height, int output_width, int output_height)
{
	std::size_t image_size = 0;
	if (!data || capacity <= 0 || output_width <= 0 || output_height <= 0 ||
		!onekvm::video_backend::nv21_size(width, height, &image_size) ||
		image_size > static_cast<std::size_t>(capacity))
		return -1;

	const auto &frame = nearest_frame(output_width, output_height);
	render(frame, frame_file(frame), data, image_size, width, height,
		width != output_width || height != output_height);
	return static_cast<int>(image_size);
}

extern "C" int render_no_signal_nv21(uint8_t *data, int capacity,
		int width, int height)
{
	return render_no_signal_nv21_for_output(data, capacity, width, height,
			width, height);
}
