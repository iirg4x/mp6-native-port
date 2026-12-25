#ifndef MP6_RAYTRACING_H
#define MP6_RAYTRACING_H

#include <stdint.h>

#include "mp6_ambient_occlusion.h"
#include "mp6_enhancements.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Mp6RtSceneSnapshot Mp6RtSceneSnapshot;
enum {
    MP6_RT_STOCK_SHADOW_DECAL = 1,
    MP6_RT_STOCK_SHADOW_PROJECTOR = 2,
};

int mp6_rt_active(void); /* requested and supported by the active renderer */
#if defined(MP6_HEADLESS_BUILD) && !defined(_WIN32)
static inline int mp6_rt_lighting_active(void) { return 0; }
#else
int mp6_rt_lighting_active(void); /* RT Lighting can supply the game frame's shadows */
#endif
int mp6_rt_ao_active(void); /* ambient requested and supported */
void mp6_rt_begin_frame(void);
void mp6_rt_shutdown(void);
#ifdef _WIN32
/* Game overlays are shared with the Windows null-renderer link. */
int mp6_rt_replace_authored_shadow(void);
#else
static inline int mp6_rt_replace_authored_shadow(void) { return 0; }
#endif
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
/* Called once after the launcher has committed the active picture settings. */
void mp6_rt_prepare_pipelines(void);
/* A draw that RT replaces must be accounted for at this camera's effect boundary. */
int mp6_rt_replace_projected_shadow(void);
int mp6_rt_take_shadow_requirement(int camera);
void mp6_rt_recording_shadow_failure(int camera);
void mp6_rt_end_frame(void);
#else
static inline void mp6_rt_end_frame(void) {}
#endif
void mp6_rt_apply_real(const Mp6AoView *view);
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
/* Ray-traced cameras are queued and lit together. Flush them before anything
 * that needs a camera's lit color or may draw over it: an overlapping camera
 * (view, or NULL for one with no perspective view), 2D or copy work, post
 * effects, the end of the 3D scene. No-op when nothing is queued. */
void mp6_rt_flush(void);
void mp6_rt_camera_configured(const Mp6AoView *view);
void mp6_fi_note_rt_flush(void);
#else
static inline void mp6_rt_flush(void) {}
#endif
#ifdef _WIN32
void mp6_rt_apply_recorded(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene, int shadowRequired);
int mp6_rt_material_begin(int camera);
void mp6_rt_material_end(int camera);
void mp6_rt_material_render(int camera, int enabled);
uint32_t mp6_rt_material_fog_revision(void);
void mp6_fi_note_rt_material(int camera, int after);
/* Relit receivers write their unlit color from their own draw while the
 * pass being recorded has the material target. */
int mp6_rt_single_draw(void);
/* Use what this camera's receivers wrote instead of the material pass. */
int mp6_rt_material_from_target(int camera);
void mp6_fi_note_rt_material_target(int camera);
/* Queues at the current EFB boundary and consumes one snapshot reference. */
void mp6_rt_apply(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene, int shadowRequired);
/* Records an admitted real-frame boundary for Unlocked FPS. */
void mp6_fi_note_rt(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene, int shadowRequired);
/* Discard a real source that omitted a shadow without queueing its replacement. */
void mp6_fi_reject_rt_source(void);
/* Game thread: can this tick supply new poses to interpolated frames? */
int mp6_fi_rt_pose_needed(void);
/* The position load used by the current HSF draw, or UINT32_MAX when FI
 * is not recording it. Called after GXLoadPosMtxImm on the game thread. */
uint32_t mp6_fi_rt_position_index(int camera, int model, uint32_t generation);
/* Bind the latest private material load to the visible mesh's tracked load. */
void mp6_fi_rt_material_source(uint32_t visible);
/* Raw GX TEX0 matrix and optional tracked load index for alpha-tested meshes. */
int mp6_fi_rt_texture_transform(float matrix[2][4], uint32_t *ordinal);
void mp6_fi_rt_note_texture_load(const void *matrix, unsigned id, int two_rows);
void mp6_fi_rt_note_texture_select(unsigned id, int supported);
uint32_t mp6_fi_rt_texture_watermark(void);
void mp6_fi_rt_material_texture_source(uint32_t visible, uint32_t watermark);
#endif

/* Both AO methods share receiver coverage and shading exclusions.
 * Scenery placement is independent of this switch. */
static inline int mp6_ao_scene_active(void)
{
#ifdef MP6_HEADLESS_BUILD
    return 0;
#elif defined(_WIN32)
    return mp6_enh_ambient_occlusion() || mp6_rt_ao_active();
#else
    return mp6_enh_ambient_occlusion() != 0;
#endif
}

#ifdef __cplusplus
}
#endif
#endif
