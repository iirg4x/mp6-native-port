/* Port-owned screen-space shading. No gameplay state or decomp implementation. */
#ifndef MP6_AMBIENT_OCCLUSION_H
#define MP6_AMBIENT_OCCLUSION_H
#ifdef __cplusplus
extern "C" {
#endif

typedef struct Mp6AoView {
    float projection[4]; /* tan(fovY/2), aspect, near, far */
    float viewport[4];   /* x, y, width, height, normalized to the EFB */
    float scissor[4];    /* normalized x, y, width, height */
    float depthRange[2]; /* GX viewport near/far */
    int camera;          /* snapshot scope; never share decal depth across cameras */
    float focus;         /* distance from the camera to its target (depth of field) */
    unsigned cameraRevision; /* still-camera scheduling hint, never proof of equal depth */
} Mp6AoView;

void mp6_ao_camera_end(int camera); /* Hu3DExec, before front sprites */
/* A foreground sprite queue draws after the current camera's scene effects. */
void mp6_spr_exec_layer_camera_set(short drawNo, short camera, short layer, int foreground);
/* Mark a hook model whose effects are drawn in world space. */
void mp6_ao_model_mark_world_effect(int model);
/* Bracket a model hook (-1 ends it). Returns true when its GX draws are
 * captured for foreground coverage. The depth-state notification remembers
 * hooks for effects that must finish before the foreground draws. */
int mp6_ao_model_hook(int camera, int model, void *hook);
void mp6_ao_overlay_draw(void);
void mp6_ao_camera_begin(int camera); /* real game camera boundary */
void mp6_ao_camera_configured(int camera); /* immediately after Hu3DCameraSet */
/* The camera's installed view (from mp6_ao_camera_configured). If an earlier
 * camera of the frame left depth where this one draws, that depth is kept
 * out of this camera's AO: it was projected through the other camera. */
void mp6_ao_camera_view(const Mp6AoView *view);
void mp6_ao_capture_inherited(int camera); /* renderer + retained frames */
void mp6_ao_camera_exclude(int camera); /* current depth segment is 2D/copy-only */
void mp6_ao_depth_about_to_clear(int camera); /* flush before Hu3DZClear destroys depth */
void mp6_ao_depth_cleared(int camera); /* after Hu3DZClear's GXEnd */
int mp6_ao_camera_has_depth(int camera); /* real-frame admission only */
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
int mp6_ao_rt_copy_texture_clear(void *destination, int shadeProjection); /* 1 if issued */
void mp6_fs_record_copy_clear(void *destination); /* already intercepted by FrameScope */
#endif
#ifdef _WIN32
/* Copy/clear a 3D scene that the game will sample for its world-space effects. */
void mp6_fs_GXCopyProjectedScene(void *destination);
#endif
void mp6_ao_decals(int camera, int after); /* brackets the original space draw */
void mp6_ao_capture_decals(int camera, int after); /* renderer + retained frames */
void mp6_ao_begin_frame(void); /* each admitted real OR interpolated frame */
void mp6_ao_register_pipeline_type(void); /* before the first-launch shader build */
void mp6_ao_apply(const Mp6AoView *view); /* real and retained-stream frames */
/* Camera boundaries are tracked for AO or for the camera effects
 * (src/gx/scene_post.cpp), which shade at the same point. */
int mp6_ao_camera_tracking(void);
void mp6_ao_shutdown(void); /* before Aurora/device teardown */
void mp6_ao_foliage_render(int camera, int enabled); /* ordered foreground coverage */
#ifdef _WIN32
/* Returns 1 when a changed view opened a new epoch. Configure it after
 * Hu3DCameraSet, once GX has the new projection installed. */
int mp6_rt_camera_before_install(int camera);
/* True when the installed viewport and scissor cover no pixels of the EFB. */
int mp6_rt_camera_empty_scissor(int camera);
/* Retain eligible GX draws from a stock Hu3D hook for ordered RT coverage. */
int mp6_rt_foreground_hook_begin(int camera);
int mp6_rt_foreground_hook_is_open(int camera);
void mp6_rt_foreground_hook_end(int camera);
#else
static inline int mp6_rt_camera_before_install(int camera) { (void)camera; return 0; }
static inline int mp6_rt_foreground_hook_begin(int camera) { (void)camera; return 0; }
static inline void mp6_rt_foreground_hook_end(int camera) { (void)camera; }
#endif
int mp6_ao_foliage_begin(int camera); /* private target, also replayed */
/* D3D12 standard 4x sample zero relative to the pixel center, in render pixels. */
#define MP6_MSAA4_SAMPLE_ZERO_X (-0.125f)
#define MP6_MSAA4_SAMPLE_ZERO_Y (-0.375f)
unsigned mp6_coverage_depth_samples(void); /* zero for a resolved depth snapshot */
/* Called after Hu3DCameraSet in an EFB coverage pass. */
void mp6_coverage_camera(int camera, float offsetX, float offsetY);
void mp6_ao_foliage_end(int camera);
/* Internal adapter boundary: resets the saved camera scope without touching
 * GPU state. Called by mp6_ao_camera_begin before the next Hu3DCameraSet. */
void mp6_ao_camera_snapshot_reset(int camera);
void mp6_ao_camera_consume(int camera); /* internal: claim one real depth epoch */
/* Called AFTER resolve_pass drains GX. Retains only values + a byte boundary,
 * never a texture/host pointer. The replay builder remaps the boundary when
 * removing offscreen and copy commands. */
void mp6_fi_note_ao(const Mp6AoView *view);
void mp6_fi_note_ao_decals(int camera, int after);
void mp6_fi_note_ao_foliage(int camera, int after);
void mp6_fi_note_ao_inherited(int camera);

#ifdef __cplusplus
}
#endif
#endif
