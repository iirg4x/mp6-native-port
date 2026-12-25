#pragma once

#include <algorithm>
#include <cstdint>

namespace mp6::xegtao {

// The depth pyramid must cover the entire AO image. Only receiver pixels
// and the denoiser's neighbours need normals and visibility. The two-pixel
// denoiser can gather up to two texels away on each of up to three passes.
// Round the origin down to whole workgroups in all three kernels.
struct DispatchRegion {
    uint32_t x, y, width, height;
    constexpr float packed_origin() const {
        return float((x / 16) | ((y / 8) << 12));
    }
};

inline constexpr DispatchRegion dispatch_region(uint32_t width, uint32_t height, uint32_t originX, uint32_t originY,
                                                const uint32_t scissor[4]) {
    // A float represents both 12-bit group offsets exactly.
    constexpr uint32_t margin = 6;
    if (width > 65536 || height > 32768 || scissor[0] < originX || scissor[1] < originY ||
        !scissor[2] || !scissor[3]) return {0, 0, width, height};
    const auto x = scissor[0] - originX, y = scissor[1] - originY;
    if (x >= width || y >= height || scissor[2] > width - x || scissor[3] > height - y)
        return {0, 0, width, height};
    const auto left = x > margin ? (x - margin) / 16 * 16 : 0u;
    const auto top = y > margin ? (y - margin) / 8 * 8 : 0u;
    return {left, top, std::min(width, x + scissor[2] + margin) - left,
            std::min(height, y + scissor[3] + margin) - top};
}

} // namespace mp6::xegtao
