#include <stdint.h>
#include <math.h>
#include <string.h>
#include "mp6_frame_thread.h"
#include "game/hu3d.h"
#include "game/init.h"
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
#include "game/object.h"
#endif
#include "mp6_ambient_occlusion.h"
#include "mp6_raytracing.h"
#include "mp6_rt_scene.h"
#include "mp6_fi_model.h"
#include "mp6_scene_post.h"
#include "mp6_enhancements.h"
#include "mp6_widescreen.h"

#ifndef MP6_HEADLESS_BUILD
extern void GX2SetEfbCoverageViewport(f32 offsetX, f32 offsetY);
#endif

#ifdef MP6_HEADLESS_BUILD
/* Common decomp objects are shared by the graphical/headless link recipes. */
int mp6_ao_foliage_begin(int camera) { (void)camera; return 0; }
void mp6_ao_foliage_end(int camera) { (void)camera; }
void mp6_ao_camera_begin(int camera) { (void)camera; }
void mp6_ao_camera_configured(int camera) { (void)camera; }
void mp6_ao_camera_exclude(int camera) { (void)camera; }
void mp6_ao_depth_cleared(int camera) { (void)camera; }
int mp6_ao_camera_has_depth(int camera) { (void)camera; return 0; }
void mp6_ao_camera_snapshot_reset(int camera) { (void)camera; }
#endif

/* Cameras whose depth of field will read the depth buffer at their end: the
 * hsfdraw adaptation remembers the translucent surfaces they draw
 * (include/mp6_dof_surface_draw.h). Never set in the headless build. */
unsigned char mp6DofSurfaceCamera[HU3D_CAM_MAX];

#ifndef MP6_HEADLESS_BUILD
/* A Hu3D camera is mutable game state.  Selector code can change it after a
 * world-space draw and before the camera-end hook, so AO must retain the
 * configuration that was actually installed by Hu3DCameraSet.  The full
 * camera copy is also used only to replay retained foliage with the same
 * projection; it is restored immediately after that private pass. */
static Mp6AoView mp6AoSavedView[HU3D_CAM_MAX];
static HU3D_CAMERA mp6AoSavedCamera[HU3D_CAM_MAX];
static unsigned char mp6AoSavedViewValid[HU3D_CAM_MAX];
#ifdef _WIN32
static float mp6AoSavedDrawFov[HU3D_CAM_MAX];
static unsigned char mp6RtEmptyScissor[HU3D_CAM_MAX];

static int empty_camera_region(const HU3D_CAMERA *c)
{
    /* A split-screen intro can have no scissor even without a usable
     * projection (m650). Clean Team parks the losing team's viewport just
     * below the EFB while leaving its old, nonempty scissor installed. */
    if (!c->scissorW || !c->scissorH) return 1;
    if (c->scissorW < 0 || c->scissorH < 0 ||
        !RenderMode || !RenderMode->fbWidth || !RenderMode->efbHeight ||
        !isfinite(c->viewportX) || !isfinite(c->viewportY) ||
        !isfinite(c->viewportW) || !isfinite(c->viewportH) ||
        c->viewportW <= 0 || c->viewportH <= 0) return 0;
    return c->viewportX >= RenderMode->fbWidth || c->viewportY >= RenderMode->efbHeight ||
           c->scissorX >= RenderMode->fbWidth || c->scissorY >= RenderMode->efbHeight ||
           c->viewportX + c->viewportW <= 0 || c->viewportY + c->viewportH <= 0 ||
           c->scissorX + c->scissorW <= 0 || c->scissorY + c->scissorH <= 0 ||
           c->viewportX >= c->scissorX + c->scissorW || c->viewportY >= c->scissorY + c->scissorH ||
           c->viewportX + c->viewportW <= c->scissorX || c->viewportY + c->viewportH <= c->scissorY;
}
#endif

static int mp6_ao_view_from_camera(int camera, const HU3D_CAMERA *c, float drawFov, Mp6AoView *view)
{
    float width, height;
    if (camera < 0 || camera >= HU3D_CAM_MAX || !c || !view || !RenderMode ||
        !RenderMode->fbWidth || !RenderMode->efbHeight ||
        c->fov <= 0 || c->fov >= 179 || c->near <= 0 || c->far <= c->near ||
        c->aspect <= 0 || c->viewportW <= 0 || c->viewportH <= 0 ||
        c->viewportFar <= c->viewportNear) return 0;
    width = RenderMode->fbWidth;
    height = RenderMode->efbHeight;
    view->projection[0] = tanf(drawFov * 0.00872664626f);
    view->projection[1] = c->aspect;
    view->projection[2] = c->near;
    view->projection[3] = c->far;
    view->viewport[0] = c->viewportX / width;
    view->viewport[1] = c->viewportY / height;
    view->viewport[2] = c->viewportW / width;
    view->viewport[3] = c->viewportH / height;
    view->scissor[0] = c->scissorX / width;
    view->scissor[1] = c->scissorY / height;
    view->scissor[2] = c->scissorW / width;
    view->scissor[3] = c->scissorH / height;
    view->depthRange[0] = c->viewportNear;
    view->depthRange[1] = c->viewportFar;
    view->camera = camera;
    {
        const float dx = c->target.x - c->pos.x, dy = c->target.y - c->pos.y, dz = c->target.z - c->pos.z;
        view->focus = sqrtf(dx * dx + dy * dy + dz * dz);
    }
    return 1;
}

void mp6_ao_camera_snapshot_reset(int camera)
{
    if (camera < 0 || camera >= HU3D_CAM_MAX) return;
    mp6AoSavedViewValid[camera] = 0;
    mp6DofSurfaceCamera[camera] = 0;
#ifdef _WIN32
    mp6RtEmptyScissor[camera] = 0;
#endif
}

void mp6_ao_camera_configured(int camera)
{
    if (camera < 0 || camera >= HU3D_CAM_MAX) return;
    mp6_ao_camera_snapshot_reset(camera);
    /* Keep the disabled path free of camera copies.  A later mid-frame enable
     * must remain fail-closed until the next explicit camera boundary. */
    if (!mp6_ao_camera_tracking()) return;
    /* Carry camera motion through the same markers as the captured view.
     * A stationary camera can still see moving geometry and animated masks. */
    if (memcmp(&mp6AoSavedCamera[camera], &Hu3DCamera[camera], sizeof(HU3D_CAMERA)) != 0)
        ++mp6AoSavedView[camera].cameraRevision;
    mp6AoSavedCamera[camera] = Hu3DCamera[camera];
    const float drawFov = mp6_widescreen_camera_draw_fov(camera, Hu3DCamera[camera].fov);
#ifdef _WIN32
    mp6AoSavedDrawFov[camera] = drawFov;
    mp6RtEmptyScissor[camera] = (unsigned char)empty_camera_region(&Hu3DCamera[camera]);
#endif
    mp6AoSavedViewValid[camera] =
        (unsigned char)mp6_ao_view_from_camera(camera, &Hu3DCamera[camera], drawFov,
                                                &mp6AoSavedView[camera]);
    mp6DofSurfaceCamera[camera] = (unsigned char)(mp6AoSavedViewValid[camera] &&
        mp6_scene_post_reads_depth(&mp6AoSavedView[camera]));
    if (mp6AoSavedViewValid[camera]) mp6_ao_camera_view(&mp6AoSavedView[camera]);
#ifdef _WIN32
    /* This camera is about to draw. An earlier one it covers is lit first. */
    mp6_rt_camera_configured(mp6AoSavedViewValid[camera] ? &mp6AoSavedView[camera] : NULL);
#endif
}

#ifdef _WIN32
int mp6_rt_camera_empty_scissor(int camera)
{
    return (unsigned)camera < HU3D_CAM_MAX && mp6RtEmptyScissor[camera];
}

int mp6_rt_camera_before_install(int camera)
{
    if ((unsigned)camera >= HU3D_CAM_MAX || !mp6AoSavedViewValid[camera] || !mp6_rt_active()) return 0;
    const HU3D_CAMERA *next = &Hu3DCamera[camera];
    const HU3D_CAMERA *previous = &mp6AoSavedCamera[camera];
    if (next->fov == previous->fov && next->near == previous->near &&
        next->far == previous->far && next->aspect == previous->aspect &&
        next->viewportX == previous->viewportX && next->viewportY == previous->viewportY &&
        next->viewportW == previous->viewportW && next->viewportH == previous->viewportH &&
        next->viewportNear == previous->viewportNear && next->viewportFar == previous->viewportFar &&
        next->scissorX == previous->scissorX && next->scissorY == previous->scissorY &&
        next->scissorW == previous->scissorW && next->scissorH == previous->scissorH &&
        memcmp(&next->pos, &previous->pos, sizeof(next->pos)) == 0 &&
        memcmp(&next->up, &previous->up, sizeof(next->up)) == 0 &&
        memcmp(&next->target, &previous->target, sizeof(next->target)) == 0 &&
        mp6_widescreen_camera_draw_fov(camera, next->fov) == mp6AoSavedDrawFov[camera]) return 0;

    /* Camera motion can run inside the first model loop and give later layers
     * a different view. Finish with the old projection and leave its GX
     * depth intact. The next view snapshots that depth before drawing. */
    if (mp6_ao_camera_has_depth(camera)) {
        /* The pad glow and puzzle outlines blend over the earlier view.
         * Preserve its per-sample colors through the lighting pass. */
        if (omcurovl == DLL_m658dll || omcurovl == DLL_m636dll)
            mp6_rt_scene_preserve_sample_colors(camera);
        mp6_ao_camera_end(camera);
    } else {
        mp6_ao_foliage_render(camera, 0);
        mp6_rt_material_render(camera, 0);
    }
    mp6_ao_camera_begin(camera);
    mp6_rt_scene_camera_begin(camera);
    return 1;
}
#endif
#endif

void mp6_coverage_camera(int camera, float offsetX, float offsetY)
{
#ifndef MP6_HEADLESS_BUILD
    if ((unsigned)camera >= HU3D_CAM_MAX) return;
    GX2SetEfbCoverageViewport(offsetX, offsetY);
#else
    (void)camera;
    (void)offsetX;
    (void)offsetY;
#endif
}

#ifndef MP6_HEADLESS_BUILD
#endif

void mp6_ao_decals(int camera, int after)
{
#ifndef MP6_HEADLESS_BUILD
    if ((mp6_enh_ambient_occlusion() || mp6_rt_active()) &&
        camera >= 0 && camera < HU3D_CAM_MAX) {
        mp6_ao_capture_decals(camera, after);
    }
#else
    (void)camera; (void)after;
#endif
}

void mp6_ao_depth_about_to_clear(int camera)
{
#ifndef MP6_HEADLESS_BUILD
    /* Hu3DZClear is a layer hook.  Its clear quad destroys the current
     * receiver depth, so flush exactly this epoch before the first clear
     * command.  The end hook consumes the epoch and therefore cannot shade
     * it again after the clear or on an empty clear layer. */
    if (mp6_ao_camera_tracking()) mp6_ao_camera_end(camera);
    /* Camera end can queue lighting. Finish it before the depth-only
     * quad in Pixel Perfect or a copy that clears the original EFB. */
    mp6_rt_flush();
#else
    (void)camera;
#endif
}

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
extern int GX2CopyTexAndTestEfbClear(void *destination, void (*beforeCopy)(int), int camera);
extern int mp6_ao_camera_depth_open(int camera);
extern void mp6_ao_full_efb_depth_cleared(int camera);

int mp6_ao_rt_copy_texture_clear(void *destination, int shadeProjection)
{
    if (!mp6_rt_active()) return 0;
    const int camera = mp6_fi_capture_camera_id();
    if ((unsigned)camera >= HU3D_CAM_MAX || !mp6AoSavedViewValid[camera] ||
        !mp6_ao_camera_depth_open(camera)) return 0;
    const unsigned char dof = mp6DofSurfaceCamera[camera];
    const unsigned char emptyScissor = mp6RtEmptyScissor[camera];
    const int capturingForeground = mp6_rt_foreground_hook_is_open(camera);
    void (*beforeCopy)(int) = shadeProjection && mp6_rt_lighting_active()
        ? mp6_ao_depth_about_to_clear : NULL;
    mp6_rt_flush();
    /* What the copy will clear follows from the write masks and target as
     * they stand in the stream now; the renderer is only asked to confirm. */
    Mp6FiScanState recorded;
    int predicted = -1;
    if (mp6_ft_verify()) {
        extern void aurora_gx_drain(void);
        aurora_gx_drain();
        if (mp6_fi_scan_state(&recorded))
            predicted = recorded.colorUpdate && recorded.zUpdate && !recorded.offscreen;
    }
    int cleared;
    if (mp6_ft_noting()) {
        /* The tick only records: the masks the copy clears with, and whether
         * it clears the EFB, are read from the recording. */
        const int known = mp6_fi_scan_state(&recorded);
        if (beforeCopy && known) {
            beforeCopy(camera);
            GXSetColorUpdate(recorded.colorUpdate);
            GXSetAlphaUpdate(recorded.alphaUpdate);
            GXSetZMode(recorded.zCompare, recorded.zFunc, recorded.zUpdate);
        }
        mp6_fs_record_copy_clear(destination);
        cleared = known && recorded.colorUpdate && recorded.zUpdate && !recorded.offscreen;
    } else {
        cleared = GX2CopyTexAndTestEfbClear(destination, beforeCopy, camera);
    }
    if (predicted >= 0) mp6_ft_check(MP6_FT_COPY_CLEAR, predicted == cleared);
    if (cleared) {
        /* The copied image is complete. Retire the cleared receiver scope
         * while keeping the exact camera projection still installed in GX. */
        mp6_ao_full_efb_depth_cleared(camera);
        mp6AoSavedViewValid[camera] = 1;
        mp6DofSurfaceCamera[camera] = dof;
        mp6RtEmptyScissor[camera] = emptyScissor;
        mp6_rt_scene_camera_begin(camera);
        if (capturingForeground) mp6_rt_foreground_hook_begin(camera);
    }
    return 1;
}
#endif

/* Native-only model role. Hook creation resets attr on every reused slot. */
#define MP6_MODEL_ATTR_WORLD_EFFECT (UINT32_C(1) << 31)

void mp6_ao_model_mark_world_effect(int model)
{
    if ((unsigned)model < HU3D_MODEL_MAX && (Hu3DData[model].attr & HU3D_ATTR_HOOKFUNC))
        Hu3DData[model].attr |= MP6_MODEL_ATTR_WORLD_EFFECT;
}

/* Remember unmarked depth-disabled hooks for passes that must run before overlays,
 * such as camera effects on the scene behind a photo frame. The safe GX
 * boundary is hook entry, before the game starts setting draw state. */
#define MP6_AO_OVERLAY_HOOKS 16
static struct {
    int model;
    void *hook;
} mp6AoOverlayHook[MP6_AO_OVERLAY_HOOKS];
static int mp6AoOverlayHookNext;
static int mp6AoHookModel = -1;
static void *mp6AoHookFunc;

int mp6_ao_model_hook(int camera, int model, void *hook)
{
    int i;
    const int worldEffect = camera >= 0 && (unsigned)model < HU3D_MODEL_MAX &&
        (Hu3DData[model].attr & MP6_MODEL_ATTR_WORLD_EFFECT);
    mp6AoHookModel = camera >= 0 ? model : -1;
    mp6AoHookFunc = camera >= 0 && !worldEffect ? hook : NULL;
    if (camera < 0 || hook == NULL) return 0;
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    /* Money Belt draws the four scanner pictures on layer 4 after
     * the room and the players. These quads write depth. Finish the
     * room first or the recessed frame darkens the item preview. */
    if (omcurovl == DLL_m622dll && (unsigned)model < HU3D_MODEL_MAX &&
        Hu3DData[model].layerNo == 4 && mp6_rt_active()) {
        if (mp6_ao_camera_tracking()) mp6_ao_camera_end(camera);
        /* A batched room can still be waiting for the next camera. */
        mp6_rt_flush();
        return 0;
    }
#endif
    if (worldEffect) return mp6_rt_foreground_hook_begin(camera);
    for (i = 0; i < MP6_AO_OVERLAY_HOOKS; i++) {
        if (mp6AoOverlayHook[i].hook == hook && mp6AoOverlayHook[i].model == model) {
#ifndef MP6_HEADLESS_BUILD
            /* A depth-disabled draw can be a particle between two world
             * layers. Ordered foreground coverage protects its pixels while
             * allowing later geometry to receive shadows in the same camera.
             * Camera post effects still require the pre-overlay boundary. */
            if (!mp6_scene_post_active() && mp6_rt_foreground_hook_begin(camera)) return 1;
            if (mp6_ao_camera_tracking()) mp6_ao_camera_end(camera);
#endif
            return 0;
        }
    }
    return mp6_rt_foreground_hook_begin(camera);
}

void mp6_ao_overlay_draw(void)
{
    int i;
    if (mp6AoHookFunc == NULL) return;
    for (i = 0; i < MP6_AO_OVERLAY_HOOKS; i++) {
        if (mp6AoOverlayHook[i].hook == mp6AoHookFunc && mp6AoOverlayHook[i].model == mp6AoHookModel) return;
    }
    mp6AoOverlayHook[mp6AoOverlayHookNext].model = mp6AoHookModel;
    mp6AoOverlayHook[mp6AoOverlayHookNext].hook = mp6AoHookFunc;
    mp6AoOverlayHookNext = (mp6AoOverlayHookNext + 1) % MP6_AO_OVERLAY_HOOKS;
}

void mp6_ao_camera_end(int camera)
{
#ifndef MP6_HEADLESS_BUILD
    const Mp6AoView *view = NULL;
    /* Admit only cameras with scene depth after their last clear. Retained FI
     * frames replay the admitted markers directly, without re-testing epochs. */
    const int hasDepth=mp6_ao_camera_has_depth(camera);
    if (camera < 0 || camera >= HU3D_CAM_MAX) return;
    if (mp6AoSavedViewValid[camera]) {
        view = &mp6AoSavedView[camera];
    }
    if (!hasDepth) {
        if (mp6_enh_ambient_occlusion() || mp6_rt_active())
            mp6_ao_foliage_render(camera, 0);
#ifdef _WIN32
        mp6_rt_material_render(camera, 0);
#endif
        mp6_dof_surface_depth(camera, 0);
        return;
    }
    /* Claim this epoch before any foliage/composite work.  A clear hook or
     * selector-end hook can call us again, but it must not shade twice. */
    mp6_ao_camera_consume(camera);
#ifdef _WIN32
    /* No worker composite can run for an empty rectangle. Retire its
     * material and coverage here without scheduling an RT job. */
    if (mp6RtEmptyScissor[camera] && mp6_rt_active()) view = NULL;
#endif
    if (!view) {
        mp6_ao_foliage_render(camera, 0);
#ifdef _WIN32
        mp6_rt_material_render(camera, 0);
#endif
        mp6_dof_surface_depth(camera, 0);
        return;
    }
    {
        const HU3D_CAMERA liveCamera = Hu3DCamera[camera];
        Hu3DCamera[camera] = mp6AoSavedCamera[camera];
        mp6_ao_foliage_render(camera, 1);
#ifdef _WIN32
        mp6_rt_material_render(camera, mp6_rt_lighting_active());
#endif
        Hu3DCamera[camera] = liveCamera;
        if (mp6_rt_active()) mp6_rt_apply_real(view);
        mp6_ao_apply(view);
        /* Ambient occlusion has read the scene depth; depth of field reads it
         * with the translucent surfaces in it. */
        Hu3DCamera[camera] = mp6AoSavedCamera[camera];
        mp6_dof_surface_depth(camera, 1);
        Hu3DCamera[camera] = liveCamera;
        mp6DofSurfaceCamera[camera] = 0;
        mp6_scene_post_apply(view, 1);
    }
#else
    (void)camera;
#endif
}
