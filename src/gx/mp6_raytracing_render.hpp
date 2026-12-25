#pragma once

#include <aurora/gfx.hpp>
#include <aurora/gx_fog.h>
#include <memory>
#include "mp6_raytracing.h"

namespace mp6::rt {
struct Mask {
    wgpu::TextureView view;
    uint32_t width = 0;
    uint32_t height = 0;

    bool matches(const aurora::gfx::EncoderTaskContext &ctx) const {
        return view && width == ctx.targetWidth && height == ctx.targetHeight;
    }
};

struct MaterialMask {
    Mask albedo;
    AuroraGxFog fog{};
    // The receivers wrote the frame's material target from their own draws.
    // albedo is then the copy texture, filled by the lighting encoder task.
    bool fromTarget = false;
};

struct SceneMasks {
    Mask inherited, decalBefore, decalAfter, foliage;
    MaterialMask material;
};

struct AmbientResult {
    // Read and written by the renderer, in the order of this camera's
    // ray-traced composite and screen-space AO encoder task.
    bool composited = false;
    // The ray-traced composite is queued behind the frame's other cameras
    // and has not run when the screen-space task is encoded. Game thread
    // writes it before either task is pushed.
    bool pending = false;
};
using AmbientResultRef = std::shared_ptr<AmbientResult>;

AmbientResultRef submit(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene,
                        SceneMasks masks, bool record, int shadowRequired);
} // namespace mp6::rt
