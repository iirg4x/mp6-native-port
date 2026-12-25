#ifndef MP6_RT_SCENE_H
#define MP6_RT_SCENE_H

#include "mp6_build.h"
/* The portable game builds do not add Aurora's SDK to their include path. */
#include "../third_party/aurora/include/aurora/raytracing_types.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef mp6rt_triangle Mp6RtTriangle;
typedef mp6rt_masked_triangle Mp6RtMaskedTriangle;
typedef mp6rt_opacity_mask Mp6RtOpacityMask;
typedef mp6rt_receiver Mp6RtReceiver;

/* Secondary-only hits have no primary lightMask. Projected receivers
 * still own their gameplay shadow if a diffuse normal is unusable. */
static inline int mp6_rt_needs_normal(const Mp6RtReceiver *receiver)
{
    return receiver->diffuse ||
           (receiver->lightMask && !(receiver->attenuation & MP6RT_RECEIVER_AUTHORED_SHADOW));
}

static inline void mp6_rt_reject_normal(Mp6RtReceiver *receiver)
{
    receiver->diffuse = receiver->diffuseMap = 0;
    if (!(receiver->attenuation & MP6RT_RECEIVER_AUTHORED_SHADOW)) {
        const Mp6RtReceiver empty = {0};
        *receiver = empty;
    }
}

#define MP6_RT_OPAQUE_MASK MP6RT_OPAQUE_MASK
#define MP6_RT_DIRECT_RANGE_SCALE 2.0f
#define MP6_RT_AO_RADIUS 32.0f
#define MP6_RT_AO_ORIGIN_BIAS 0.65f
/* HSF_OBJECT flag for assets exported with 253 as full vertex alpha. */
#define MP6_HSF_SOLID_ALPHA_253 (1u << 28)
/* Port-owned HSF_CONSTDATA attr, copied with linked meshes and savestates. */
#define MP6_RT_CONST_SHADOW_DECAL (UINT32_C(1) << 31)
/* The board transform hook owns this marker during each mesh traversal. */
#define MP6_RT_CONST_CAMERA_CULLED (UINT32_C(1) << 30)
/* Baked enclosure geometry keeps AO and receivers without blocking world lights. */
#define MP6_RT_CONST_AO_ONLY (UINT32_C(1) << 29)
/* Keep the original draw and hooks for contact artwork and attachment
 * markers. Neither is physical geometry for shadow or AO rays. */
#define MP6_RT_CONST_RASTER_ONLY (UINT32_C(1) << 28)
/* Flat paint follows lighting on the surface beneath it, without adding
 * another blocker above the ground. */
#define MP6_RT_CONST_RECEIVER_ONLY (UINT32_C(1) << 27)
/* Only particular material batches in this mesh belong to the ceiling. */
#define MP6_RT_CONST_MIXED_ENCLOSURE (UINT32_C(1) << 26)
/* Bits 20..22 of HSF_CONSTDATA.attr lock the X, Y and Z scale tracks.
 * Store one mutually exclusive surface role in bits 23..25 instead.
 * These values must be compared as a field, never tested as flags. */
#define MP6_RT_CONST_SURFACE_MASK (UINT32_C(7) << 23)
/* Preserve the authored surface color while still receiving and casting shadows. */
#define MP6_RT_CONST_BAKED_LIGHTING (UINT32_C(4) << 23)
/* An effect that covers the receiver behind it without writing scene depth. */
#define MP6_RT_CONST_COLOR_LAYER (UINT32_C(2) << 23)
/* Keep the GX shadow in the raster input to effects or the lighting composite. */
#define MP6_RT_CONST_CAPTURE_INPUT (UINT32_C(1) << 23)
/* A smooth convex surface cannot shadow itself from the outside. */
#define MP6_RT_CONST_SMOOTH_CONVEX (UINT32_C(3) << 23)
/* Keep a depth-independent GX projection on this receiver. */
#define MP6_RT_CONST_NATIVE_PROJECTOR (UINT32_C(5) << 23)
/* Trace the gameplay projection without masking it with the room light. */
#define MP6_RT_CONST_PROJECTOR_LIGHT_ONLY (UINT32_C(6) << 23)
/* Apply the projected shadow to the final color after overlays or refraction. */
#define MP6_RT_CONST_PROJECTOR_TINT (UINT32_C(7) << 23)
#define MP6_RT_CONST_ASSET_FLAGS (MP6_RT_CONST_SHADOW_DECAL | MP6_RT_CONST_AO_ONLY | \
                                  MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_RECEIVER_ONLY | \
                                  MP6_RT_CONST_MIXED_ENCLOSURE | MP6_RT_CONST_SURFACE_MASK)

static inline uint32_t mp6_rt_surface_role(uint32_t attr)
{
    return attr & MP6_RT_CONST_SURFACE_MASK;
}

/* Optional local-space replay input. Indices address the FI deformation
 * snapshots when the corresponding array was blended on the raster replay. */
typedef struct Mp6RtReplayTriangle {
    float position[3][3];
    float normal[3][3];
    float uv[3][2]; /* TEX0 coordinates before applying the replay matrix. */
    uint16_t position_index[3];
    uint16_t normal_index[3];
} Mp6RtReplayTriangle;

enum {
    MP6_RT_ATTENUATION_NONE = 0,
    MP6_RT_ATTENUATION_SPOT = 1,
};

enum {
    MP6_RT_RECEIVER_NONE,
    MP6_RT_RECEIVER_RELIGHT,
    MP6_RT_RECEIVER_BAKED,
    MP6_RT_RECEIVER_AUTHORED,
};

enum {
    MP6_RT_CASTER_TWILA_STAFF = 1,
    MP6_RT_CASTER_TWILA_BODY = 2,
    MP6_RT_CASTER_QA_OBJECT = 4,
    MP6_RT_CASTER_UI = 8,
    MP6_RT_CASTER_AUTHORED_SHADOW = 16,
    MP6_RT_CASTER_AUTHORED_ONLY = 32,
    MP6_RT_CASTER_CAMERA_CULLED = 64,
    MP6_RT_CASTER_PROJECTOR_ONLY = 128,
    MP6_RT_CASTER_RASTER_EXCLUDED = 256,
    MP6_RT_CASTER_AO_ONLY = 512,
    MP6_RT_CASTER_RECEIVER_ONLY = 1024,
    MP6_RT_CASTER_NATIVE_CONTACT = 2048,
};

/* Host-only hint for specifically certified repeating geometry. HSF's
 * authored display-list flags occupy low bits. */
#define MP6_RT_DRAW_HINT_RASTER_EXCLUDED UINT32_C(0x80000000)

typedef struct Mp6RtCaster {
    size_t first_triangle;
    size_t triangle_count;
    int model;
    uint32_t generation;
    int material;
    unsigned flags;
    uint32_t replay_position; /* GX position-load ordinal, or UINT32_MAX. */
    uint32_t replay_texture; /* GX texture-load ordinal, or UINT32_MAX. */
    uintptr_t position_array; /* Opaque identity in the deformed-buffer census. */
    uintptr_t normal_array;
    uint8_t authored_opacity; /* Constant GX opacity used by the original caster pass. */
} Mp6RtCaster;

enum {
    MP6_RT_LIGHT_DIRECTIONAL = 1,
    MP6_RT_LIGHT_POINT = 2,
    MP6_RT_MAX_LIGHTS = 8,
};

typedef struct Mp6RtLight {
    float position[3];
    float direction[3]; /* From source to scene. */
    float weight;
    int kind;
    int slot; /* Bit in an RT receiver's light mask. Unchanged globals prefer their Hu3D slot. */
    float color[3];
    float cos_atten[3];
    float dist_atten[3];
} Mp6RtLight;

/* The foreground pass blends color over zero. Its alpha can start at
 * zero or at the quarter-opacity marker protecting a character from AO. */
typedef enum Mp6RtCharacterLayer {
    MP6_RT_LAYER_NONE,
    MP6_RT_LAYER_CLEAR,
    MP6_RT_LAYER_OVER_CHARACTER
} Mp6RtCharacterLayer;

typedef struct Mp6RtSceneSnapshot {
    const Mp6RtTriangle *triangles;
    const Mp6RtReplayTriangle *replay_triangles; /* One per triangle on a sealed FI capture. */
    const Mp6RtReceiver *receivers; /* One entry per triangle. */
    const Mp6RtMaskedTriangle *masked_triangles; /* NULL for a scene with only opaque triangles. */
    const Mp6RtOpacityMask *opacity_masks;
    const uint8_t *opacity_texels;
    const mp6rt_diffuse_block *diffuse_blocks;
    uint32_t diffuse_block_count;
    size_t opacity_mask_count;
    size_t opacity_texel_count;
    size_t triangle_count;
    const Mp6RtCaster *casters;
    size_t caster_count;
    size_t light_count;
    Mp6RtLight lights[MP6_RT_MAX_LIGHTS];
    float shadow_tint[4];
    float authored_shadow_position[3];
    float authored_shadow_frustum[4]; /* Tan half-angle X/Y, near and far. */
    float authored_shadow_axes[3][3]; /* Active view to the authored projector's camera. */
    float authored_shadow_aim_distance; /* GX world distance from projector to its target. */
    int global_illumination; /* Captured diffuse colors for this frame, including FI replays. */
    int has_shadow_only_receivers;
    int has_authored_shadow_receivers;
    int camera;
    int raised_board_spaces; /* The spaces can bridge holes in a grated walkway. */
    int preserve_additive_light; /* Light the surface before adding sparks or dust. */
    int preserve_sample_colors; /* Later layers add color to the individual MSAA samples. */
    int white_highlights; /* White additive effects can end within one MSAA pixel. */
    int pad_glow; /* A launch light can meet the edge of a shoe. */
    int impact_flash; /* Hit effects can overlap an unlit character. */
    int separate_lighting; /* Keep replacement colors apart from blended lighting. */
    Mp6RtCharacterLayer character_layer;
} Mp6RtSceneSnapshot;

typedef struct Mp6RtWritableGeometry {
    Mp6RtTriangle *triangles;
    Mp6RtReceiver *receivers;
    Mp6RtMaskedTriangle *masked_triangles;
} Mp6RtWritableGeometry;

/* The HSF draw thread transfers ownership at the scene composition boundary.
 * A snapshot owns all its data and can outlive both HSF model memory and GX
 * submission. Retain and release may be called on the render thread. */
struct Mp6AoView;
Mp6RtSceneSnapshot *mp6_rt_scene_take(const struct Mp6AoView *view, unsigned target_width, unsigned target_height);
void mp6_rt_scene_retain(const Mp6RtSceneSnapshot *snapshot);
void mp6_rt_scene_release(const Mp6RtSceneSnapshot *snapshot);
void mp6_rt_scene_drop_storage(void); /* Device teardown. Live snapshots may outlast it. */
/* Allocate an owned copy of the scene metadata and private geometry backing.
 * With share_masks, immutable cutouts may stay in the source atlas. Their
 * writable pointer is then NULL. Fill every writable element before publishing.
 * A failed allocation clears the output view and returns NULL. */
Mp6RtSceneSnapshot *mp6_rt_scene_alloc_pose(const Mp6RtSceneSnapshot *source,
                                           Mp6RtWritableGeometry *geometry, int share_masks);
/* Initialize [begin, end) within the source bounds. Set triangles to NULL
 * to copy attributes only. Concurrent callers must use disjoint intervals. */
void mp6_rt_scene_copy_range(const Mp6RtSceneSnapshot *source,
                             const Mp6RtWritableGeometry *geometry, size_t begin, size_t end);
/* The output view may be used to fill the clone before publishing it. */
Mp6RtSceneSnapshot *mp6_rt_scene_clone(const Mp6RtSceneSnapshot *source,
                                      Mp6RtWritableGeometry *geometry);

/* Game-thread HSF integration. */
struct Hu3DDrawObj_s;
struct Hu3DModel_s;
struct HsfFace_s;
struct HsfMaterial_s;
void mp6_rt_scene_shadow_frame_begin(void);
void mp6_rt_scene_shadow_model(int model);
void mp6_rt_scene_capture_shadow_model(const struct Hu3DDrawObj_s *draw);
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
/* Deferred shadow hook. Copy a row-major grid of HuVecF points while the
 * projector is active. Adjacent rows form a GX triangle strip. */
void mp6_rt_scene_capture_shadow_grid(int model, const float matrix[3][4], const void *points,
                                     int rows, int columns, uint8_t intensity, const char *name);
/* After a final projected-shadow reset, keep this instance lit and
 * available for ambient contact without casting from the room lights. */
void mp6_rt_scene_end_world_shadow(int model);
void mp6_rt_scene_preserve_sample_colors(int camera);
void mp6_rt_scene_character_layer(int camera, Mp6RtCharacterLayer layer);
#endif
void mp6_rt_scene_camera_begin(int camera);
void mp6_rt_scene_camera_end(int camera);
int mp6_rt_scene_capturing(void);
void mp6_rt_scene_tag_twila(int body, int staff);
/* Mark the base model before creating links, or toggle an instance as it
 * moves into or out of UI. Authored UI shadows use the game's shadow flags. */
void mp6_rt_scene_mark_ui(int model, int enabled);
int mp6_rt_scene_ui_model(const struct Hu3DModel_s *model);
/* Classify a newly-created model using the original decoded resource ID. */
void mp6_rt_scene_classify_asset(int model, uint32_t file);
/* Use the live model's mesh when its stock proxy casts. Pass -1 to clear a
 * model slot's association when the slot is reused. */
void mp6_rt_scene_set_shadow_proxy(int model, int proxy);
/* Project the live shape at the warning height until impact, then let
 * the grounded model cast normally. */
void mp6_rt_scene_set_shadow_warning(int model, int proxy, int active);
int mp6_rt_scene_ui_draw(const struct Hu3DDrawObj_s *draw);
int mp6_rt_scene_projected_receiver(const struct Hu3DDrawObj_s *draw);
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
/* Draw this layer over the underlying projection without replacing its depth. */
int mp6_rt_scene_projection_overlay(const struct Hu3DDrawObj_s *draw, unsigned material_id);
/* Test the material before deciding whether to remove its GX shadow stage. */
int mp6_rt_scene_projected_material(const struct Hu3DDrawObj_s *draw,
                                    const struct HsfMaterial_s *material, float inverse_alpha);
#endif
int mp6_rt_scene_casts_projected_shadow(const struct Hu3DDrawObj_s *draw);
int mp6_rt_scene_culled_world(const struct Hu3DDrawObj_s *draw);
void mp6_rt_scene_submit_culled_caster(const struct Hu3DDrawObj_s *draw,
                                      const struct HsfFace_s *face, int face_count, float inverse_alpha,
                                      unsigned draw_flags, int world);
int mp6_rt_scene_perspective_draw(void);
/* Called after opaque admission, with the flags from the HSF draw batch. */
int mp6_rt_scene_receiver_material(const struct Hu3DDrawObj_s *draw, const struct HsfFace_s *face,
                                   unsigned draw_flags);
/* Returns the receiver kind when the captured batch can also be replayed. */
int mp6_rt_scene_submit(const struct Hu3DDrawObj_s *draw, const struct HsfFace_s *face,
                        int face_count, float inverse_alpha, unsigned draw_flags,
                        uint32_t replay_position);

#ifdef __cplusplus
}
#endif
#endif
