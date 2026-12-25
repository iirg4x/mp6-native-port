#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "game/hu3d.h"
#include "game/init.h"
#include "game/omovl.h"
#include "mp6_ambient_occlusion.h"
#include "mp6_enhancements.h"
#include "mp6_raytracing.h"
#include "mp6_widescreen.h"

HU3D_CAMERA Hu3DCamera[HU3D_CAM_MAX];
OMOVL omcurovl = -1;
static HU3D_MODEL models[HU3D_MODEL_MAX];
HU3D_MODEL *Hu3DData = models;
static GXRenderModeObj mode;
GXRenderModeObj *RenderMode = &mode;
static int calls;
static int decalCalls, decalCamera, decalAfter;
static int foliageCalls, foliageCamera, foliageEnabled;
static int tanfCalls;
static int rayTracingActive, shadowCalls;
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
static int materialCalls, materialCamera, materialEnabled, directLightingCalls;
static int rtRestarts, rtRestartCamera;
static int copyCamera = -1, copyCalls, copyClearsEfb;
static int directLighting, copyPrepares;
static int copyDestination;
static int rawHookCamera = -1, rawHookStarts;
#endif
static float drawFov;
static Mp6AoView captured;
static Mp6AoView shadowView;
/* Keep the production conversion observable: AO-off camera configuration must
 * not pay for projection conversion, while enabled configuration still does. */
float tanf(float radians) { ++tanfCalls; return (float)tan((double)radians); }
uint64_t mp6_host_monotonic_ns(void) { return 0; }
void mp6_ao_apply(const Mp6AoView *view) {
    if (mp6_enh_ambient_occlusion()) { ++calls; captured = *view; }
}
int mp6_rt_active(void) { return rayTracingActive; }
void mp6_rt_apply_real(const Mp6AoView *view) {
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    assert(materialCamera == view->camera && materialEnabled == directLighting);
    directLightingCalls += directLighting;
    assert(materialCalls == directLightingCalls);
#endif
    ++shadowCalls;
    shadowView = *view;
}
float mp6_widescreen_camera_draw_fov(int camera, float fov) {
    (void)camera;
    return drawFov > 0.0f ? drawFov : fov;
}
static int cameraPostEffects;
int mp6_scene_post_active(void) { return cameraPostEffects; }
int mp6_ao_camera_tracking(void) { return mp6_enh_ambient_occlusion() || mp6_rt_active(); }
void mp6_scene_post_apply(const Mp6AoView *view, int noteMarker) { (void)view; (void)noteMarker; }
int mp6_scene_post_reads_depth(const Mp6AoView *view) { (void)view; return 0; }
void mp6_ao_camera_view(const Mp6AoView *view) { (void)view; }
void mp6_dof_surface_depth(int camera, int enabled) { (void)camera; (void)enabled; }
void mp6_ao_capture_decals(int camera, int after) { ++decalCalls; decalCamera = camera; decalAfter = after; }
void mp6_ao_foliage_render(int camera, int enabled) {
    ++foliageCalls; foliageCamera = camera; foliageEnabled = enabled;
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    if (rawHookCamera == camera) rawHookCamera = -1;
#endif
}
#ifndef MP6_HEADLESS_BUILD
static int sceneHasDepth=1;
static unsigned char mockDepthEpoch[HU3D_CAM_MAX];
int mp6_ao_camera_has_depth(int camera) {
    return sceneHasDepth && mp6_ao_camera_tracking() && camera>=0 && camera<HU3D_CAM_MAX &&
           mockDepthEpoch[camera] != 0;
}
/* The view self-test links the C adapter in isolation, so provide the narrow
 * renderer-side epoch seam as a deterministic mock.  This preserves the
 * production contract being tested: begin opens one candidate epoch, end
 * consumes it exactly once, exclusion retires it, and clear starts a fresh
 * depth scope without touching other cameras. */
void mp6_ao_camera_begin(int camera) {
    if (camera < 0 || camera >= HU3D_CAM_MAX) return;
    mockDepthEpoch[camera] = 1;
    mp6_ao_camera_snapshot_reset(camera);
}
void mp6_ao_camera_consume(int camera) {
    if (camera >= 0 && camera < HU3D_CAM_MAX) mockDepthEpoch[camera] = 0;
}
void mp6_ao_camera_exclude(int camera) {
    if (camera < 0 || camera >= HU3D_CAM_MAX) return;
    mockDepthEpoch[camera] = 0;
    mp6_ao_camera_snapshot_reset(camera);
}
void mp6_ao_depth_cleared(int camera) {
    if (camera < 0 || camera >= HU3D_CAM_MAX) return;
    mockDepthEpoch[camera] = 1;
    mp6_ao_camera_snapshot_reset(camera);
}
#endif
static int coverageCalls;
static float coverageOffset[2];
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
static int preservedCamera = -1;
void mp6_rt_scene_preserve_sample_colors(int camera) {
    assert(mp6_ao_camera_has_depth(camera));
    preservedCamera = camera;
}
void mp6_rt_scene_camera_begin(int camera) {
    ++rtRestarts;
    rtRestartCamera = camera;
}
int mp6_fi_capture_camera_id(void) { return copyCamera; }
int mp6_ao_camera_depth_open(int camera) { return mockDepthEpoch[camera] != 0; }
void mp6_ao_full_efb_depth_cleared(int camera) {
    mp6_ao_depth_cleared(camera);
    mp6_ao_foliage_render(camera, 0);
}
int mp6_rt_lighting_active(void) { return directLighting; }
void mp6_rt_flush(void) {}
void mp6_rt_camera_configured(const Mp6AoView *view) { (void)view; }
/* The stream-side answers and their check against the renderer are not under test. */
#include "mp6_frame_thread.h"
static int recording, scanKnown, rawCopies, restored;
static Mp6FiScanState scan;
int mp6_fi_scan_state(Mp6FiScanState *state) { *state = scan; return scanKnown; }
int mp6_ft_noting(void) { return recording; }
void GXSetColorUpdate(GXBool enabled) { assert(recording && enabled == scan.colorUpdate); restored |= 1; }
void GXSetAlphaUpdate(GXBool enabled) { assert(recording && enabled == scan.alphaUpdate); restored |= 2; }
void mp6_fs_GXSetZMode(GXBool compare, GXCompare function, GXBool update) {
    assert(recording && compare == scan.zCompare && function == scan.zFunc && update == scan.zUpdate);
    restored |= 4;
}
/* The intercepted call would re-enter mp6_ao_rt_copy_texture_clear recursively. */
void mp6_fs_GXCopyTex(void *destination, GXBool clear) { (void)destination; (void)clear; abort(); }
void mp6_fs_record_copy_clear(void *destination) {
    assert(recording && destination == &copyDestination);
    ++rawCopies;
}
void aurora_gx_drain(void) {}
int GX2CopyTexAndTestEfbClear(void *destination, void (*beforeCopy)(int), int camera) {
    assert(destination == &copyDestination);
    if (beforeCopy) {
        const int shadowCallsBeforeCopy = shadowCalls;
        assert(camera == copyCamera);
        beforeCopy(camera);
        assert(shadowCalls == shadowCallsBeforeCopy + 1);
        ++copyPrepares;
    }
    ++copyCalls;
    return copyClearsEfb;
}
int mp6_rt_foreground_hook_begin(int camera) {
    if (!rayTracingActive || camera != 3) return 0;
    rawHookCamera = camera;
    ++rawHookStarts;
    return 1;
}
int mp6_rt_foreground_hook_is_open(int camera) { return camera == rawHookCamera; }
void mp6_rt_material_render(int camera, int enabled) {
    if (enabled) {
        assert(foliageCamera == camera && foliageEnabled);
        ++materialCalls;
    }
    materialCamera = camera;
    materialEnabled = enabled;
}
#elif defined(_WIN32)
int mp6_rt_foreground_hook_begin(int camera) { (void)camera; return 0; }
#endif
void GX2SetEfbCoverageViewport(f32 offsetX, f32 offsetY) {
    ++coverageCalls;
    coverageOffset[0]=offsetX;
    coverageOffset[1]=offsetY;
}

int main(void) {
    Mp6EnhValues settings;
    mp6_enh_defaults(&settings);
    assert(settings.ambientOcclusion == 0);
    mode.fbWidth = 1280;
    mode.efbHeight = 480;
    Hu3DData[1].attr = HU3D_ATTR_HOOKFUNC;
    mp6_ao_model_mark_world_effect(-1);
    mp6_ao_model_mark_world_effect(HU3D_MODEL_MAX);
    mp6_ao_model_mark_world_effect(2);
    assert(Hu3DData[2].attr == 0);
    HU3D_CAMERA *c = &Hu3DCamera[0];
    c->fov = 60; c->aspect = 8.0f/3.0f; c->near = 20; c->far = 10000;
    c->viewportX = 320; c->viewportY = 120; c->viewportW = 640; c->viewportH = 240;
    c->scissorX = 400; c->scissorY = 160; c->scissorW = 400; c->scissorH = 160;
    c->viewportNear = 0.1f; c->viewportFar = 0.9f;
    mp6_coverage_camera(0,0,0);
#ifdef MP6_HEADLESS_BUILD
    assert(coverageCalls==0);
#else
    assert(coverageCalls==1 && coverageOffset[0]==0 && coverageOffset[1]==0);
    mp6_coverage_camera(0,-MP6_MSAA4_SAMPLE_ZERO_X,-MP6_MSAA4_SAMPLE_ZERO_Y);
    assert(coverageCalls==2 && coverageOffset[0]==0.125f && coverageOffset[1]==0.375f);
    mp6_coverage_camera(-1,0,0); mp6_coverage_camera(HU3D_CAM_MAX,0,0);
    assert(coverageCalls==2);
#endif
    mp6_ao_camera_end(0);
    assert(calls == 0);
    mp6_ao_decals(0, 0); mp6_ao_decals(0, 1);
    assert(decalCalls == 0);
    mp6_ao_camera_begin(0);
    const int tanfBeforeOffConfigure = tanfCalls;
    mp6_ao_camera_configured(0);
    assert(tanfCalls == tanfBeforeOffConfigure);
    settings.ambientOcclusion = 1;
    mp6_enh_set_values(&settings);
#ifndef MP6_HEADLESS_BUILD
    /* A Party 3D pass snapshots its projection at camera entry.  Mutating
     * Hu3DCamera after the model draw must not make AO use the following
     * orthographic/UI camera. */
    mp6_ao_camera_begin(0);
    mp6_ao_camera_end(0);
    assert(calls == 0 && foliageEnabled == 0); /* no-view scope discards, never submits */
    const int foliageBeforeParty = foliageCalls;
    mp6_ao_camera_begin(0);
    const int tanfBeforeOnConfigure = tanfCalls;
    mp6_ao_camera_configured(0);
    assert(tanfCalls == tanfBeforeOnConfigure + 1);
    c->fov = 120; c->aspect = 0.75f; c->near = 2; c->far = 3;
    c->viewportX = 7; c->viewportY = 8; c->viewportW = 9; c->viewportH = 10;
    c->scissorX = 11; c->scissorY = 12; c->scissorW = 13; c->scissorH = 14;
    c->viewportNear = 0.2f; c->viewportFar = 0.3f;
    mp6_ao_camera_end(0);
    assert(calls == 1 && foliageCalls == foliageBeforeParty + 1 &&
           foliageCamera == 0 && foliageEnabled == 1);
    assert(fabsf(captured.projection[0] - 0.57735027f) < 1e-6f);
    assert(captured.projection[1] == 8.0f/3.0f && captured.projection[2] == 20 && captured.projection[3] == 10000);
    assert(captured.viewport[0] == .25f && captured.viewport[1] == .25f &&
           captured.viewport[2] == .5f && captured.viewport[3] == .5f);
    assert(captured.scissor[0] == 400.0f/1280 && captured.scissor[3] == 160.0f/480);
    assert(captured.depthRange[0] == .1f && captured.depthRange[1] == .9f);
    /* One depth epoch admits one composite.  A repeated end hook and the
     * following 2D feedback scope must not apply AO a second time. */
    mp6_ao_camera_end(0);
    assert(calls == 1);
    mp6_ao_camera_exclude(0);
    mp6_ao_camera_exclude(0); /* repeated UI boundary remains idempotent */
    mp6_ao_camera_end(0);
    assert(calls == 1);
    /* A clear flushes any still-pending 3D epoch before retiring its depth.
     * The post-clear UI/feedback segment must not replay that same AO. */
    mp6_ao_camera_begin(0);
    mp6_ao_camera_configured(0);
    mp6_ao_depth_about_to_clear(0);
    assert(calls == 2);
    mp6_ao_depth_cleared(0);
    mp6_ao_camera_end(0);
    assert(calls == 2);
    /* A clear retires the old epoch; newly drawn Party geometry is eligible
     * again and still uses the view captured at its own begin. */
    c->fov = 72; c->aspect = 1.5f; c->near = 10; c->far = 5000;
    c->viewportX = 20; c->viewportY = 30; c->viewportW = 800; c->viewportH = 400;
    c->scissorX = 25; c->scissorY = 35; c->scissorW = 700; c->scissorH = 300;
    c->viewportNear = 0.05f; c->viewportFar = 0.95f;
    mp6_ao_camera_begin(0);
    mp6_ao_camera_configured(0);
    c->fov = 135; c->aspect = 0.25f; c->near = 1; c->far = 2;
    mp6_ao_camera_end(0);
    assert(calls == 3 && captured.camera == 0);
    assert(fabsf(captured.projection[0] - tanf(72.0f * 0.00872664626f)) < 1e-6f);
    assert(captured.projection[1] == 1.5f && captured.projection[2] == 10 && captured.projection[3] == 5000);
    assert(captured.viewport[0] == 20.0f/1280 && captured.viewport[1] == 30.0f/480 &&
           captured.viewport[2] == 800.0f/1280 && captured.viewport[3] == 400.0f/480);
    /* Invalid views remain a no-work path, even after a valid epoch. */
    c->fov = -1; mp6_ao_camera_begin(0); mp6_ao_camera_configured(0); mp6_ao_camera_end(0);
    c->fov = 72; c->near = 0; mp6_ao_camera_begin(0); mp6_ao_camera_configured(0); mp6_ao_camera_end(0);
    c->near = 10; c->far = 2; mp6_ao_camera_begin(0); mp6_ao_camera_configured(0); mp6_ao_camera_end(0);
    c->far = 5000; c->viewportH = 0; mp6_ao_camera_begin(0); mp6_ao_camera_configured(0); mp6_ao_camera_end(0);
    assert(calls == 3);
#ifdef _WIN32
    /* An invalid projection alone does not grant permission to drop a shadow. */
    assert(!mp6_rt_camera_empty_scissor(0));
    c->scissorH = 0;
    mp6_ao_camera_configured(0);
    assert(mp6_rt_camera_empty_scissor(0) && !mp6_rt_camera_empty_scissor(1));
    c->viewportH = 400; c->scissorH = 1;
    assert(mp6_rt_camera_empty_scissor(0)); /* GX still has the old scissor. */
    mp6_ao_camera_configured(0);
    assert(!mp6_rt_camera_empty_scissor(0));
    c->scissorW = 0;
    mp6_ao_camera_configured(0);
    assert(mp6_rt_camera_empty_scissor(0));
    /* Clean Team's result view keeps the other camera's scissor, but
     * moves that viewport just below the EFB. No job or retry is due. */
    rayTracingActive = 1;
    c->scissorX = 322; c->scissorW = 320; c->scissorY = 0; c->scissorH = 480;
    c->viewportX = 640; c->viewportW = 576; c->viewportY = 480; c->viewportH = 480;
    mp6_ao_camera_begin(0); mp6_ao_camera_configured(0);
    assert(mp6_rt_camera_empty_scissor(0));
    c->viewportY = 479;  /* Do not re-evaluate a mutable camera at camera end. */
    mp6_ao_camera_end(0);
    assert(!shadowCalls && calls == 3 && !materialEnabled && !foliageEnabled);
    mp6_ao_camera_begin(0); mp6_ao_camera_configured(0);
    assert(!mp6_rt_camera_empty_scissor(0)); /* Two columns, one row. */
    c->viewportX = 642;
    mp6_ao_camera_configured(0);
    assert(mp6_rt_camera_empty_scissor(0));
    c->viewportX = -254;
    mp6_ao_camera_configured(0);
    assert(mp6_rt_camera_empty_scissor(0));
    c->viewportX += 0.5f;
    mp6_ao_camera_configured(0);
    assert(!mp6_rt_camera_empty_scissor(0));
    c->scissorX = -20; c->scissorW = 19;
    mp6_ao_camera_configured(0);
    assert(mp6_rt_camera_empty_scissor(0));
    c->scissorW = 21;
    mp6_ao_camera_configured(0);
    assert(!mp6_rt_camera_empty_scissor(0));
    c->viewportX = NAN;
    mp6_ao_camera_configured(0);
    assert(!mp6_rt_camera_empty_scissor(0));
    rayTracingActive = 0;
    mp6_ao_camera_begin(0);
    assert(!mp6_rt_camera_empty_scissor(0));
    assert(!mp6_rt_camera_empty_scissor(-1) && !mp6_rt_camera_empty_scissor(HU3D_CAM_MAX));
#endif
    /* A second real camera follows the same rule, and a clear-only camera
     * cannot admit AO until geometry starts a fresh epoch. */
    c->fov = 72; c->aspect = 1.5f; c->near = 10; c->far = 5000;
    c->viewportX = 20; c->viewportY = 30; c->viewportW = 800; c->viewportH = 400;
    c->viewportH = 400; c->scissorX = 25; c->scissorY = 35; c->scissorW = 700; c->scissorH = 300;
    c->viewportNear = 0.05f; c->viewportFar = 0.95f;
    Hu3DCamera[3] = Hu3DCamera[0];
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3); mp6_ao_camera_end(3);
    assert(calls == 4 && captured.camera == 3);
    sceneHasDepth = 0;
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3); mp6_ao_camera_end(3);
    assert(calls == 4); /* clear/UI-only camera must not schedule AO */
    sceneHasDepth = 1;
    mp6_ao_depth_cleared(3);
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3); mp6_ao_camera_end(3);
    assert(calls == 5 && captured.camera == 3);
#else
    mp6_ao_camera_end(0);
#endif
    mp6_ao_decals(0, 0); mp6_ao_decals(0, 1);
    mp6_ao_decals(-1, 0); mp6_ao_decals(HU3D_CAM_MAX, 1);
#ifdef MP6_HEADLESS_BUILD
    assert(calls == 0);
    assert(decalCalls == 0);
#else
    assert(calls == 5);
    assert(captured.camera == 3);
    assert(decalCalls == 2 && decalCamera == 0 && decalAfter == 1);
    mp6_ao_camera_end(-1); mp6_ao_camera_end(HU3D_CAM_MAX);
#endif
    settings.ambientOcclusion = 42;
    mp6_enh_set_values(&settings);
    assert(mp6_enh_ambient_occlusion() == 0);
    int disabledCalls = calls;
#ifndef MP6_HEADLESS_BUILD
    const int tanfBeforeDisabledConfigure = tanfCalls;
    mp6_ao_camera_begin(0); mp6_ao_camera_configured(0); mp6_ao_camera_end(0);
    assert(tanfCalls == tanfBeforeDisabledConfigure);
    /* Ray-traced shadows admit the camera independently of AO and use the
     * widened field of view that Hu3DCameraSet actually placed in GX. */
    rayTracingActive = 1;
#ifdef _WIN32
    directLighting = 1;
#endif
    mp6_rt_shadows_set_enabled(1);
    drawFov = 90.0f;
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3); mp6_ao_camera_end(3);
    assert(shadowCalls == 1 && shadowView.camera == 3 && foliageEnabled);
    mp6_ao_camera_end(3);
    assert(shadowCalls == 1);
#ifdef _WIN32
    assert(materialCalls == 1 && !materialEnabled);
    assert(mp6_ao_model_hook(3, 1, &drawFov) == 1);
    mp6_ao_overlay_draw();
    assert(mp6_ao_model_hook(-1, 0, NULL) == 0);
    /* On a later frame the same depth-disabled hook can precede world
     * geometry. Capturing its coverage must leave the camera open. */
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3);
    assert(mp6_ao_model_hook(3, 1, &drawFov) == 1);
    assert(mp6_ao_camera_has_depth(3) && shadowCalls == 1);
    mp6_ao_model_hook(-1, 0, NULL);
    mp6_ao_camera_end(3);
    assert(shadowCalls == 2 && materialCalls == 2);
    /* Camera effects read the displayed color and must precede the overlay
     * when enabled. The camera end still runs exactly once. */
    cameraPostEffects = 1;
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3);
    assert(mp6_ao_model_hook(3, 1, &drawFov) == 0);
    assert(!mp6_ao_camera_has_depth(3) && shadowCalls == 3);
    mp6_ao_model_hook(-1, 0, NULL);
    mp6_ao_camera_end(3);
    assert(shadowCalls == 3 && materialCalls == 3);
    cameraPostEffects = 0;

    /* A camera model can move during its first layer. Finish that layer in
     * its installed scope and let the next view use the same camera ID. */
    mp6_ao_camera_begin(0); mp6_ao_camera_configured(0);
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3);
    const int tanfBeforeViewCheck = tanfCalls;
    omcurovl = DLL_m658dll;
    assert(!mp6_rt_camera_before_install(3));
    assert(preservedCamera == -1);
    assert(shadowCalls == 3 && rtRestarts == 0);
    Hu3DCamera[3].pos.z += 30.0f;
    Hu3DCamera[3].near = 50;
    assert(mp6_rt_camera_before_install(3));
    assert(shadowCalls == 4 && materialCalls == 4 && rtRestarts == 1 && rtRestartCamera == 3);
    assert(preservedCamera == 3);
    preservedCamera = -1;
    assert(tanfCalls == tanfBeforeViewCheck);
    assert(shadowView.projection[2] == 10 && shadowView.camera == 3);
    assert(Hu3DCamera[3].pos.z == 30.0f && Hu3DCamera[3].near == 50);
    assert(mp6_ao_camera_has_depth(0));
    mp6_ao_camera_configured(3);
    assert(!mp6_rt_camera_before_install(3));
    assert(shadowCalls == 4 && rtRestarts == 1);
    mp6_ao_camera_end(3);
    assert(shadowCalls == 5 && materialCalls == 5 && shadowView.projection[2] == 50);

    /* A new empty scope does not composite or clear the existing depth. */
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3);
    sceneHasDepth = 0;
    Hu3DCamera[3].pos.z += 30.0f;
    assert(mp6_rt_camera_before_install(3));
    assert(shadowCalls == 5 && materialCalls == 5 && rtRestarts == 2);
    assert(preservedCamera == -1);
    omcurovl = -1;
    sceneHasDepth = 1;

    /* A copy with write masks or an offscreen target keeps the original epoch;
     * a full EFB clear starts clean without replacing the installed view. */
    directLighting = 0; /* Direct lighting unavailable while ray-traced AO still runs. */
    assert(!mp6_ao_rt_copy_texture_clear(&copyDestination, 0) && copyCalls == 0);
    copyCamera = 3;
    mp6_ao_camera_configured(3);
    assert(mp6_rt_foreground_hook_begin(3));
    const int initialRawHookStarts = rawHookStarts;
    assert(mp6_ao_rt_copy_texture_clear(&copyDestination, 1) && copyCalls == 1);
    assert(copyPrepares == 0); /* ambient ray tracing alone uses a plain copy */
    assert(shadowCalls == 5 && rtRestarts == 2 && mp6_ao_camera_has_depth(3));
    assert(rawHookStarts == initialRawHookStarts && mp6_rt_foreground_hook_is_open(3));
    copyClearsEfb = 1;
    Hu3DCamera[3].near = 70;
    sceneHasDepth = 0;
    assert(mp6_ao_rt_copy_texture_clear(&copyDestination, 0) && copyCalls == 2);
    assert(shadowCalls == 5 && rtRestarts == 3 && rtRestartCamera == 3);
    assert(rawHookStarts == initialRawHookStarts + 1 && mp6_rt_foreground_hook_is_open(3));
    assert(!mp6_ao_camera_has_depth(3));
    sceneHasDepth = 1;
    mp6_ao_camera_end(3);
    assert(shadowCalls == 6 && shadowView.projection[2] == 50);
    assert(!materialEnabled && materialCalls == 5);
    assert(!mp6_ao_rt_copy_texture_clear(&copyDestination, 0) && copyCalls == 2);
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3);
    mp6_ao_camera_exclude(3);
    assert(!mp6_ao_rt_copy_texture_clear(&copyDestination, 0) && copyCalls == 2);
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3);
    rayTracingActive = 0;
    assert(!mp6_ao_rt_copy_texture_clear(&copyDestination, 0) && copyCalls == 2);
    rayTracingActive = 1;

    /* Projected effects sample shaded color. Restart depth tracking only when
     * the copy clears, so a masked copy cannot create a false camera scope. */
    directLighting = 1;
    mp6_ao_camera_configured(3);
    assert(mp6_rt_foreground_hook_begin(3));
    assert(mp6_ao_rt_copy_texture_clear(&copyDestination, 1) && copyCalls == 3);
    assert(copyPrepares == 1 && shadowCalls == 7 && rtRestarts == 4);
    assert(mp6_rt_foreground_hook_is_open(3) && mp6_ao_camera_depth_open(3));
    copyClearsEfb = 0;
    assert(mp6_ao_rt_copy_texture_clear(&copyDestination, 1) && copyCalls == 4);
    assert(copyPrepares == 2 && shadowCalls == 8 && rtRestarts == 4);
    assert(!mp6_ao_camera_depth_open(3));

    /* The frame thread records a single copy even when the write masks
     * are unknown. A full projected copy shades before restoring them. */
    recording = 1;
    mp6_ao_camera_begin(3); mp6_ao_camera_configured(3);
    assert(mp6_ao_rt_copy_texture_clear(&copyDestination, 1));
    assert(rawCopies == 1 && !restored && rtRestarts == 4 && shadowCalls == 8);
    scanKnown = 1;
    scan = (Mp6FiScanState){.zCompare=1, .zFunc=GX_LEQUAL, .zUpdate=1, .colorUpdate=1, .offscreen=1};
    assert(mp6_ao_rt_copy_texture_clear(&copyDestination, 0));
    assert(rawCopies == 2 && !restored && rtRestarts == 4 && shadowCalls == 8);
    scan.offscreen = 0;
    assert(mp6_ao_rt_copy_texture_clear(&copyDestination, 1));
    assert(rawCopies == 3 && restored == 7 && rtRestarts == 5 && shadowCalls == 9);
    assert(copyCalls == 4 && mp6_ao_camera_depth_open(3));
    recording = 0;

    /* The same previously recognized depth-disabled hook stays in the
     * scene when its owner explicitly identifies it as a world effect. */
    const int shadowsBeforeWorldEffect = shadowCalls;
    cameraPostEffects = 1;
    mp6_ao_model_mark_world_effect(1);
    mp6_ao_camera_begin(3);
    mp6_ao_camera_configured(3);
    assert(mp6_ao_model_hook(3, 1, &drawFov) == 1);
    mp6_ao_overlay_draw();
    assert(mp6_ao_camera_has_depth(3) && shadowCalls == shadowsBeforeWorldEffect);
    mp6_ao_model_hook(-1, 0, NULL);
    mp6_ao_camera_end(3);
    assert(shadowCalls == shadowsBeforeWorldEffect + 1);

    /* Hook creation resets the model's attributes on reuse. Without an
     * explicit world role, a learned overlay needs the pre-hook boundary. */
    Hu3DData[1].attr = HU3D_ATTR_HOOKFUNC;
    mp6_ao_camera_begin(3);
    mp6_ao_camera_configured(3);
    assert(mp6_ao_model_hook(3, 1, &drawFov) == 0);
    assert(!mp6_ao_camera_has_depth(3) && shadowCalls == shadowsBeforeWorldEffect + 2);
    mp6_ao_model_hook(-1, 0, NULL);
    mp6_ao_camera_end(3);
    assert(shadowCalls == shadowsBeforeWorldEffect + 2);
    cameraPostEffects = 0;
#endif
    mp6_rt_shadows_set_enabled(0);
    assert(fabsf(shadowView.projection[0] - 1.0f) < 1e-6f);
    mp6_ao_decals(3, 0);
    assert(decalCalls == 3 && decalCamera == 3);
#else
    mp6_ao_model_mark_world_effect(1);
    assert(mp6_ao_model_hook(0, 1, &drawFov) == 0);
    mp6_ao_overlay_draw();
    mp6_ao_model_hook(-1, 0, NULL);
    assert(shadowCalls == 0);
#endif
    assert(calls == disabledCalls); /* disabled AO performs no scene work */
    for (int preset = 1; preset <= MP6_ENH_PRESET_MODERN_PLUS; ++preset) {
        mp6_enh_preset_values(preset, &settings);
        assert(settings.ambientOcclusion == 0);
    }
    puts("AO view mapping, validation, opt-in presets and headless isolation: PASS");
}
