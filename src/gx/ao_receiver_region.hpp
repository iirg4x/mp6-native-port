#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mp6::ao {

// A conservative pixel bound for the shader's inside(uv) test. One spare
// pixel at each end covers rounding at pixel centres, including reduced
// depth sampled by a full-resolution receiver just inside the camera.
inline void receiver_axis(uint32_t size, float viewportLo, float viewportExtent,
                          float scissorLo, float scissorExtent, uint32_t &first, uint32_t &last) {
    const float viewportHi = viewportLo + viewportExtent;
    const float scissorHi = scissorLo + scissorExtent;
    if (!std::isfinite(viewportLo) || !std::isfinite(viewportHi) ||
        !std::isfinite(scissorLo) || !std::isfinite(scissorHi)) {
        first = 0;
        last = size;
        return;
    }
    const float lo = std::max({viewportLo, scissorLo, 0.0f});
    const float hi = std::min({viewportHi, scissorHi, 1.0f});
    first = uint32_t(std::clamp(std::floor(lo * float(size)) - 1.0f, 0.0f, float(size)));
    last = uint32_t(std::clamp(std::ceil(hi * float(size)) + 1.0f, float(first), float(size)));
}

struct ReceiverRegion {
    uint32_t targetWidth = 0, targetHeight = 0;
    uint32_t x = 0, y = 0, width = 0, height = 0;

    bool clipped(uint32_t w, uint32_t h) const {
        return w == targetWidth && h == targetHeight && (width < w || height < h);
    }
};

inline ReceiverRegion receiver_region(uint32_t w, uint32_t h, const float *viewport, const float *scissor) {
    uint32_t x, y, right, bottom;
    receiver_axis(w, viewport[0], viewport[2], scissor[0], scissor[2], x, right);
    receiver_axis(h, viewport[1], viewport[3], scissor[1], scissor[3], y, bottom);
    return {w, h, x, y, right - x, bottom - y};
}

inline bool whole_view(const float *viewport, const float *scissor) {
    for (const float *rect : {viewport, scissor})
        if (rect[0] != 0 || rect[1] != 0 || rect[2] != 1 || rect[3] != 1) return false;
    return true;
}

// Subimages keep the original sampling grid.
// Keep three clear texels for the bilateral kernel beyond every edge
// that isn't already at the edge of the full image.
struct CameraImage {
    uint32_t x, y, width, height;
};

inline CameraImage camera_image(uint32_t width, uint32_t height, const ReceiverRegion &r) {
    CameraImage image{0, 0, width, height};
    if (!r.clipped(width, height) || !r.width || !r.height) return image;
    const auto axis = [](uint32_t size, uint32_t first, uint32_t count,
                         uint32_t &origin, uint32_t &extent) {
        const uint32_t start = first > 3 ? first - 3 : 0;
        const uint32_t end = std::min(first + count + 3, size);
        // Common split layouts share an allocation, even when fractional
        // viewport edges round in different directions on adjacent views.
        extent = std::min(size, (end - start + 31u) & ~31u);
        origin = std::min(start, size - extent);
    };
    axis(width, r.x, r.width, image.x, image.width);
    axis(height, r.y, r.height, image.y, image.height);
    return image;
}

// The worker can reuse one set of images across different views. Wait
// for the largest view to settle before shrinking it. A growing view
// returns to the full allocation immediately, even during a transition.
class CameraWindows {
    struct Size {
        uint32_t w = 0, h = 0;
        bool operator==(const Size &) const = default;
    };
    Size target, allocated, largest, previous;
    uint64_t frame = 0;
    unsigned frames = 0;

public:
    CameraImage select(uint64_t id, uint32_t width, uint32_t height, const ReceiverRegion &r) {
        const Size size{width, height};
        auto image = camera_image(width, height, r);
        if (target != size) {
            *this = {};
            target = allocated = size;
            frame = id;
        }
        if (frame != id) {
            if (largest == previous) {
                if (frames < 8 && ++frames == 8) allocated = largest;
            } else {
                previous = largest;
                frames = 1;
            }
            largest = {};
            frame = id;
        }
        largest.w = std::max(largest.w, image.width);
        largest.h = std::max(largest.h, image.height);
        if (largest.w > allocated.w || largest.h > allocated.h) {
            allocated = target;
            frames = 0;
        }
        image.width = allocated.w;
        image.height = allocated.h;
        image.x = std::min(image.x, width - image.width);
        image.y = std::min(image.y, height - image.height);
        return image;
    }
};

} // namespace mp6::ao
