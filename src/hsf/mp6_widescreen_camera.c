/* On-screen Hu3D cameras use native coordinates at the API boundary.
 * Shadow/reflection targets use GX directly and are deliberately unaffected. */
#include "game/hu3d.h"
#include "mp6_widescreen.h"
#include <string.h>

typedef struct {
    int live;
    float aspect, x, width;
    float scissorX, scissorWidth;
    int nativeTarget;
    int centeredScissor;
    float maxScale;
    int nativeCentered;
} MP6WSCamera;

static MP6WSCamera cameras[HU3D_CAM_MAX];

static float camera_scale(int index)
{
    return cameras[index].nativeTarget || cameras[index].nativeCentered
               ? 1.0f : mp6_widescreen_scale_factor();
}

/* A native-centred camera keeps its 4:3 rectangle and moves it right by the
 * left margin, so a split-screen layout stays one centred 4:3 block. */
static float camera_shift(int index)
{
    return cameras[index].nativeCentered ? 320.0f * (mp6_widescreen_scale_factor() - 1.0f) : 0.0f;
}

static unsigned int clipped_span(unsigned int origin, unsigned int extent, unsigned int limit)
{
    /* Animated splits subtract their inset even as a losing view reaches
     * zero. A wrapped -4 must stay empty, never become a huge GPU scissor. */
    if (origin >= limit || extent > 0x7fffffffU) return 0;
    return extent > limit - origin ? limit - origin : extent;
}

static void clip_interval(float origin, float extent, float limit,
                          s16 *start, s16 *size)
{
    if (!isfinite(origin) || !isfinite(extent) || extent <= 0) {
        *start = *size = 0;
        return;
    }
    limit = fminf(limit, 32767.0f);
    float left = fminf(limit, fmaxf(0, origin));
    float right = fminf(limit, fmaxf(left, origin + extent));
    *start = (s16)(left + 0.5f);
    *size = (s16)((int)(right + 0.5f) - *start);
}

static void apply_camera(int index)
{
    MP6WSCamera *native = &cameras[index];
    HU3D_CAMERA *camera = &Hu3DCamera[index];
    float scale = camera_scale(index);
    float shift = camera_shift(index);
    if (!native->live || camera->fov == -1.0f) return;
    camera->aspect = native->aspect * scale;
    camera->viewportX = native->x * scale + shift;
    camera->viewportW = native->width * scale;
    /* Map endpoints together: adjacent split-screen rectangles must agree on
     * the same pixel, including animated splits and zero-width hidden views. */
    if (native->centeredScissor || native->nativeCentered) {
        /* A world-projected cutout follows the unchanged native composition,
         * not a proportional split of the widened framebuffer. */
        clip_interval(native->scissorX + 320.0f * (scale - 1.0f) + shift,
                      native->scissorWidth, 640.0f * scale + 2.0f * shift,
                      &camera->scissorX, &camera->scissorW);
    } else {
        camera->scissorX = (unsigned int)(native->scissorX * (double)scale + 0.5);
        camera->scissorW = (unsigned int)(((double)native->scissorX + native->scissorWidth) * scale + 0.5)
                           - camera->scissorX;
    }
}

void mp6_widescreen_camera_created(int bits)
{
    int i;
    for (i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i))) continue;
        cameras[i] = (MP6WSCamera){1, Hu3DCamera[i].aspect, 0.0f, 640.0f, 0, 640, 0, 0, 0.0f, 0};
        apply_camera(i);
    }
}

void mp6_widescreen_camera_forget(int bits)
{
    int i;
    for (i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i))) continue;
        /* The rectangles stay, as the engine's do: a killed camera comes back
         * when its perspective is set again (m652's second pane). */
        cameras[i].live = cameras[i].nativeTarget = cameras[i].centeredScissor = 0;
        cameras[i].nativeCentered = 0;
        cameras[i].maxScale = 0.0f;
    }
}

void mp6_widescreen_camera_native_centered(int bits, int enabled)
{
    for (int i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i)) || !cameras[i].live) continue;
        cameras[i].nativeCentered = enabled != 0;
        apply_camera(i);
    }
}

float mp6_widescreen_camera_view_scale(int index)
{
    if (index < 0 || index >= HU3D_CAM_MAX || !cameras[index].live) return mp6_widescreen_scale_factor();
    return camera_scale(index);
}

void mp6_widescreen_camera_native_target(int bits, int enabled)
{
    for (int i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i)) || !cameras[i].live) continue;
        cameras[i].nativeTarget = enabled != 0;
        apply_camera(i);
    }
}

void mp6_widescreen_camera_centered_scissor(int bits, int enabled)
{
    for (int i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i)) || !cameras[i].live) continue;
        cameras[i].centeredScissor = enabled != 0;
        apply_camera(i);
    }
}

void mp6_widescreen_camera_max_scale(int bits, float maxScale)
{
    for (int i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i)) || !cameras[i].live) continue;
        cameras[i].maxScale = maxScale;
    }
}

float mp6_widescreen_camera_draw_fov(int index, float fov)
{
    if (index < 0 || index >= HU3D_CAM_MAX || !cameras[index].live ||
        cameras[index].maxScale < 1.0f || cameras[index].nativeTarget) return fov;
    return mp6_widescreen_partial_cover_fov(fov, cameras[index].maxScale);
}

void mp6_widescreen_camera_perspective(int index, float aspect)
{
    cameras[index].aspect = aspect;
    cameras[index].live = 1;
    apply_camera(index);
}

void mp6_widescreen_camera_cutout(int bits, float x, float y, float width, float height)
{
    for (int i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i)) || !cameras[i].live) continue;
        cameras[i].centeredScissor = 1;
        cameras[i].scissorX = x;
        cameras[i].scissorWidth = width;
        clip_interval(y, height, 480, &Hu3DCamera[i].scissorY, &Hu3DCamera[i].scissorH);
        apply_camera(i);
    }
}

void mp6_widescreen_camera_viewport(int index, float x, float width)
{
    cameras[index].x = x;
    cameras[index].width = width;
    Hu3DCamera[index].viewportX = x * camera_scale(index) + camera_shift(index);
    Hu3DCamera[index].viewportW = width * camera_scale(index);
}

void mp6_widescreen_camera_scissor(int index, unsigned int x, unsigned int width)
{
    HU3D_CAMERA *camera = &Hu3DCamera[index];
    cameras[index].scissorX = x < 640 ? x : 640;
    cameras[index].scissorWidth = clipped_span(x, width, 640);
    /* The native setter has just assigned Y/H. Clip them without storing a
     * vertical baseline or interfering with viewport/FOV animation. */
    camera->scissorH = clipped_span(camera->scissorY, camera->scissorH, 480);
    if (camera->scissorY > 480) camera->scissorY = 480;
    apply_camera(index);
}

void mp6_widescreen_camera_reapply(void)
{
    int i;
    /* No cached FOV/near/far/height/position: a cinematic or a minigame can
     * animate those every tick. Only the horizontal mapping belongs here. */
    for (i = 0; i < HU3D_CAM_MAX; ++i) apply_camera(i);
}

/* Horizontal placement of a world point in a live widened camera: depth along
 * the view axis, signed distance along the screen's right axis, and the half
 * width of the native 4:3 frame at that depth. Returns 0 when widescreen is
 * off for that camera or its pose is degenerate. */
static int camera_side(int index, const float point[3], float *depth, float *side,
                       float *nativeHalf, float right[3])
{
    const HU3D_CAMERA *camera = &Hu3DCamera[index];
    float scale = camera_scale(index);
    if (!cameras[index].live || camera->fov == -1.0f || scale <= 1.0f) return 0;
    float f[3] = {camera->target.x - camera->pos.x, camera->target.y - camera->pos.y,
                  camera->target.z - camera->pos.z};
    float r[3] = {f[1] * camera->up.z - f[2] * camera->up.y,
                  f[2] * camera->up.x - f[0] * camera->up.z,
                  f[0] * camera->up.y - f[1] * camera->up.x};
    float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    float rl = sqrtf(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    if (fl <= 0.0f || rl <= 0.0f) return 0;
    float d[3] = {point[0] - camera->pos.x, point[1] - camera->pos.y, point[2] - camera->pos.z};
    *depth = (d[0] * f[0] + d[1] * f[1] + d[2] * f[2]) / fl;
    *side = (d[0] * r[0] + d[1] * r[1] + d[2] * r[2]) / rl;
    *nativeHalf = *depth * tanf(camera->fov * 0.008726646f) * camera->aspect / scale;
    for (int k = 0; k < 3; ++k) right[k] = r[k] / rl;
    return 1;
}

int mp6_widescreen_offstage_offset(int bits, const float point[3], float offset[3])
{
    offset[0] = offset[1] = offset[2] = 0.0f;
    for (int i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i))) continue;
        if (!cameras[i].live || Hu3DCamera[i].fov == -1.0f) continue;
        float depth, side, nativeHalf, right[3];
        if (!camera_side(i, point, &depth, &side, &nativeHalf, right)) return 0;
        if (depth <= 0.0f || fabsf(side) <= nativeHalf) return 0;
        float push = nativeHalf * (camera_scale(i) - 1.0f) * (side < 0.0f ? -1.0f : 1.0f);
        for (int k = 0; k < 3; ++k) offset[k] = right[k] * push;
        return 1;
    }
    return 0;
}

int mp6_widescreen_native_stretch_offset(int bits, const float point[3], float offset[3])
{
    for (int k = 0; k < 3; ++k) offset[k] = 0.0f;
    for (int i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i))) continue;
        if (!cameras[i].live || Hu3DCamera[i].fov == -1.0f) continue;
        float depth, side, nativeHalf, right[3];
        if (!camera_side(i, point, &depth, &side, &nativeHalf, right)) return 0;
        if (depth <= 0.0f) return 0;
        float push = side * (camera_scale(i) - 1.0f);
        for (int k = 0; k < 3; ++k) offset[k] = right[k] * push;
        return 1;
    }
    return 0;
}

int mp6_widescreen_margin_visible(int bits, const float point[3], float radius)
{
    for (int i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i))) continue;
        float depth, side, nativeHalf, right[3];
        if (!camera_side(i, point, &depth, &side, &nativeHalf, right)) continue;
        if (depth + radius <= 0.0f) continue;
        if (fabsf(side) - radius <= nativeHalf * camera_scale(i)) return 1;
    }
    return 0;
}

/* Native-frame fade (mp6_widescreen.h). Port-owned per model slot. */
static uint16_t fadeBits[HU3D_MODEL_MAX];
static float fadeRadius[HU3D_MODEL_MAX];
static float fadeCenter[HU3D_MODEL_MAX][3];
static int16_t fadeLeader[HU3D_MODEL_MAX]; /* leader slot + 1, 0 = own */

void mp6_widescreen_native_fade(int16_t modelId, int bits, float radius)
{
    if (modelId < 0 || modelId >= HU3D_MODEL_MAX) return;
    fadeBits[modelId] = (uint16_t)(bits > 0 ? bits : 0);
    fadeLeader[modelId] = 0;
    if (bits <= 0) {
        for (int i = 0; i < HU3D_MODEL_MAX; ++i) {
            if (fadeLeader[i] == modelId + 1) fadeBits[i] = 0, fadeLeader[i] = 0;
        }
    }
    fadeRadius[modelId] = radius > 0.0f ? radius : 0.0f;
    fadeCenter[modelId][0] = fadeCenter[modelId][1] = fadeCenter[modelId][2] = 0.0f;
    if (bits > 0 && !(Hu3DData[modelId].attr & (1u << 4)) && Hu3DData[modelId].hsf) {
        /* The meshes' own bounds centre: a sprite card drawn above its origin
         * projects well outside the origin under a high camera. */
        const HSF_DATA *hsf = Hu3DData[modelId].hsf;
        float lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY};
        for (int o = 0; o < hsf->objectNum; ++o) {
            const HSF_OBJECT *obj = &hsf->object[o];
            if (obj->type != 2) continue;
            const float *mn = &obj->mesh.mesh.min.x, *mx = &obj->mesh.mesh.max.x;
            for (int k = 0; k < 3; ++k) {
                lo[k] = fminf(lo[k], mn[k]);
                hi[k] = fmaxf(hi[k], mx[k]);
            }
        }
        if (lo[0] <= hi[0])
            for (int k = 0; k < 3; ++k) fadeCenter[modelId][k] = 0.5f * (lo[k] + hi[k]);
    }
}

/* The share of a sphere's horizontal extent inside the native 4:3 width of the
 * first live widened camera in `bits`; 1 when none is widened. */
static float native_share(int bits, const float point[3], float radius)
{
    for (int i = 0; i < HU3D_CAM_MAX; ++i) {
        if (!((unsigned int)bits & (1u << i))) continue;
        float depth, side, nativeHalf, right[3];
        if (!camera_side(i, point, &depth, &side, &nativeHalf, right)) continue;
        if (depth <= 0.0f) return 1.0f; /* behind the camera: nothing to reveal */
        float r = radius > 1.0f ? radius : 1.0f;
        float share = (nativeHalf - (fabsf(side) - r)) / (2.0f * r);
        return share <= 0.0f ? 0.0f : share >= 1.0f ? 1.0f : share;
    }
    return 1.0f;
}

int mp6_widescreen_native_fade_registered(int modelIndex)
{
    return modelIndex >= 0 && modelIndex < HU3D_MODEL_MAX && fadeBits[modelIndex] != 0;
}

void mp6_widescreen_native_fade_follow(int16_t modelId, int16_t leaderId)
{
    if (modelId < 0 || modelId >= HU3D_MODEL_MAX || leaderId < 0 || leaderId >= HU3D_MODEL_MAX ||
        leaderId == modelId) return;
    fadeBits[modelId] = 1; /* registered; the leader's cameras decide */
    fadeRadius[modelId] = 0.0f;
    fadeLeader[modelId] = (int16_t)(leaderId + 1);
}

float mp6_widescreen_native_fade_model(int modelIndex)
{
    if (modelIndex < 0 || modelIndex >= HU3D_MODEL_MAX || !fadeBits[modelIndex]) return 1.0f;
    if (fadeLeader[modelIndex]) {
        int leader = fadeLeader[modelIndex] - 1;
        return fadeLeader[leader] ? 1.0f : mp6_widescreen_native_fade_model(leader);
    }
    const HU3D_MODEL *model = &Hu3DData[modelIndex];
    /* The bounds centre placed as Hu3D draws the model: pos * rot * scale. */
    const float *c = fadeCenter[modelIndex];
    Mtx rot;
    fn_80022E38(rot, model->rot.x, model->rot.y, model->rot.z);
    const float local[3] = {c[0] * model->scale.x, c[1] * model->scale.y, c[2] * model->scale.z};
    float point[3];
    for (int k = 0; k < 3; ++k)
        point[k] = rot[k][0] * local[0] + rot[k][1] * local[1] + rot[k][2] * local[2];
    point[0] += model->pos.x;
    point[1] += model->pos.y;
    point[2] += model->pos.z;
    return native_share(fadeBits[modelIndex], point, fadeRadius[modelIndex]);
}

float mp6_widescreen_native_fade_particle(int modelIndex, const float point[3], float radius)
{
    if (modelIndex < 0 || modelIndex >= HU3D_MODEL_MAX || !fadeBits[modelIndex]) return 1.0f;
    const HU3D_MODEL *model = &Hu3DData[modelIndex];
    /* Particle models draw unrotated and unscaled at their position. */
    const float world[3] = {model->pos.x + point[0], model->pos.y + point[1],
                            model->pos.z + point[2]};
    return native_share(fadeBits[modelIndex], world, radius);
}

void mp6_widescreen_camera_widen(int bits, float fov, float nearZ, float farZ, float aspect, float height)
{
    Hu3DCameraPerspectiveSet(bits, fov, nearZ, farZ, aspect);
    Hu3DCameraViewportSet(bits, 0.0f, 0.0f, 640.0f, height, 0.0f, 1.0f);
    Hu3DCameraScissorSet(bits, 0, 0, 640, (unsigned int)height);
}
