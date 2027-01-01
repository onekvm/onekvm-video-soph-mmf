#pragma once

#include <cstddef>
#include <cstdint>
#include <tuple>
#include <vector>

namespace onekvm::video_backend {

bool nv21_size(int width, int height, std::size_t *size);

// One entry per owner. Raw source frames and bound VPSS submissions have
// different lifetimes, even when they use the same artwork.
class NoSignalImage {
public:
    enum class Result { Cached, Updated, Error };

    Result load(int width, int height, int output_width, int output_height);
    const uint8_t *data() const { return pixels_.data(); }
    std::size_t size() const { return pixels_.size(); }
    void release() { std::vector<uint8_t>().swap(pixels_); }

private:
    // Input and output geometry, device, inode, mtime seconds and nanoseconds.
    using Key = std::tuple<int, int, int, int, uint64_t, uint64_t, int64_t, int64_t>;
    Key key_{};
    std::vector<uint8_t> pixels_;
};

} // namespace onekvm::video_backend
