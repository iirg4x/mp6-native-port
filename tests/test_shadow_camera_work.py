"""Execute the actual per-camera shadow scheduling block, not a Python model."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from tools import build
from tests.test_widescreen_effects import patched

ROOT = Path(__file__).resolve().parents[1]


class ShadowCameraWork(unittest.TestCase):
    def test_projector_replacement_is_decided_per_material(self):
        source = patched('src/game/hsfdraw.c')
        foliage = (ROOT / 'include/mp6_ao_foliage_draw.h').read_text()
        def inline(name):
            start = foliage.index(name)
            return foliage[start:foliage.index('\n}', start) + 2] + '\n'
        self.assertIn('SetKColor(tevStage, mp6LayerShadowAlpha(constData->shadowAlpha));', source)
        self.assertIn('saved->layerShadow=mp6ProjectedFallback(draw,material);', foliage)
        self.assertIn('mp6AoLayerShadow=saved->layerShadow;', foliage)
        self.assertIn('mp6AoLayerShadow=0;', foliage)
        begin = source.index('static inline BOOL mp6FiniteShadowDraw(')
        end = source.index('\n}', source.index('static inline BOOL mp6ProjectedShadowActive(')) + 2
        harness = r'''
#include <assert.h>
#include <math.h>
#include <stddef.h>
#ifndef _WIN32
#define _WIN32 1
#endif
typedef int BOOL;
enum { FALSE = 0, HU3D_CONST_SHADOW_MAP = 8 };
typedef struct { int model; float matrix[3][4]; } HU3D_DRAW_OBJ;
typedef struct { int supported; } HSF_MATERIAL;
static struct { int attr; } state = {HU3D_CONST_SHADOW_MAP}, *Hu3DObjInfoP = &state;
static int mp6RtMaterialDrawing, shadowModelDrawF, mp6AoFoliageDrawing, mp6DofSurfaceDrawing;
static int projected = 1, map = 1, sky, requirements;
static int mp6AoLayerShadow;
#define mp6_rt_scene_projected_receiver(draw) projected
#define mp6_ao_background_surface(draw) sky
#define mp6_rt_stock_map() map
#define mp6_shadow_native_active() map
#define mp6_rt_scene_projected_material(draw, material, alpha) ((material)->supported)
#define mp6_shadow_receives_raster(object) (!projected && map)
#define mp6_shadow_draw_raster(object) (projected ? (++requirements, 0) : map)
''' + inline('static inline int mp6ProjectedFallback(') + inline('static inline unsigned mp6LayerShadowAlpha(') + source[begin:end] + r'''
int main(void) {
    HU3D_DRAW_OBJ draw = {0};
    HSF_MATERIAL glass = {0}, floor = {1};
    for (int axis = 0; axis < 3; ++axis) {
        draw.matrix[axis][3] = axis == 0 ? INFINITY : NAN;
        assert(!mp6FiniteShadowDraw(&draw));
        assert(!mp6ProjectedShadowActive(&draw, &floor) && !requirements);
        draw.matrix[axis][3] = 0;
    }
    assert(mp6FiniteShadowDraw(&draw));
    /* Matrix setup is shared by all materials. Glass keeps the original map. */
    assert(mp6ProjectedShadowActive(&draw, NULL));
    assert(mp6ProjectedShadowActive(&draw, &glass));
    assert(!requirements);
    assert(!mp6ProjectedShadowActive(&draw, &floor) && requirements == 1);
    sky = 1;
    assert(!mp6ProjectedShadowActive(&draw, NULL));
    assert(!mp6ProjectedShadowActive(&draw, &floor) && requirements == 1);
    sky = 0;
    mp6AoFoliageDrawing = 1;
    assert(!mp6ProjectedShadowActive(&draw, &floor) && requirements == 1);
    assert(mp6LayerShadowAlpha(200) == 200);
    mp6AoLayerShadow = mp6ProjectedFallback(&draw, &glass);
    assert(mp6ProjectedShadowActive(&draw, &glass) && requirements == 1);
    assert(mp6LayerShadowAlpha(200) == 140 && mp6LayerShadowAlpha(255) == 179);
    mp6AoLayerShadow = mp6ProjectedFallback(&draw, &floor);
    assert(!mp6ProjectedShadowActive(&draw, &floor) && requirements == 1);
    assert(mp6LayerShadowAlpha(255) == 255);
    mp6AoFoliageDrawing = 0;
    /* With no map an unsupported surface must still fail closed. */
    map = 0;
    assert(!mp6ProjectedShadowActive(&draw, &glass) && requirements == 2);
    map = 1;
    projected = 0;
    assert(mp6ProjectedShadowActive(&draw, &floor) && requirements == 2);
    return 0;
}
'''
        self.run_native(harness)

    def test_rt_capture_opens_with_its_own_shadow_pass(self):
        source = patched('src/game/hsfman.c')
        begin = source.index('        mp6_fi_capture_camera(Hu3DCameraNo);')
        end = source.index('        for(projP=', begin)
        harness = r'''
#include <assert.h>
#include "mp6_decomp_names.h"
#ifndef _WIN32
#define _WIN32 1
#endif
static int Hu3DShadowBuf[HU3D_CAM_MAX], *Hu3DShadow, Hu3DCameraNo, Hu3DShadowCamBit;
static int lbl_802C01A4, captured;
#define mp6_fi_capture_camera(camera) ((void)0)
#define mp6_ao_camera_begin(camera) ((void)0)
#define GXInvalidateVtxCache() ((void)0)
static void mp6_rt_scene_camera_begin(int camera) {
    assert(camera == Hu3DCameraNo);
    captured = (int)(Hu3DShadow - Hu3DShadowBuf);
}
static int open_camera(int camera) {
    int cameraBit;
    Hu3DCameraNo = camera;
    captured = -1;
''' + source[begin:end] + r'''
    return captured;
}
int main(void) {
    /* Hu3DShadowExec leaves the last rendered map selected. */
    Hu3DShadowCamBit = 3;
    Hu3DShadow = &Hu3DShadowBuf[1];
    if (open_camera(0) != 0 || open_camera(1) != 1) return 1;
    Hu3DShadowCamBit = 1;
    if (open_camera(0) != 0 || open_camera(1) != 0) return 2;
    return 0;
}
'''
        self.run_native(harness)

    def test_shadow_target_matches_the_copy_and_keeps_hooks_isolated(self):
        source = patched('src/game/hsfman.c')
        execute = source.index('static void Hu3DShadowExec(BOOL bgColorF)\n{')
        begin = source.index('    const s32 shadowSize', execute)
        prepare = source[begin:source.index('    MTXLookAt(', begin)]
        finish = source.index('    if(raster) {', source.index('    fn_80020024();', begin))
        copy = source[finish:source.index('    GXSetViewport(0.0f', finish)]
        harness = r'''
#include <assert.h>
#include <stdint.h>
typedef int BOOL, s32;
typedef uint16_t u16;
enum { GX_TRUE = 1, GX_CTF_R8 = 40 };
static struct { int size; void *buf; } shadow, *lbl_802C01AC = &shadow;
static struct {
    int raster, destination, side, border, scale, open, closes, copies, clears;
} state;
static int mp6_shadow_native_active(void) { return state.raster; }
static int mp6_shadow_latched_size(const void *buf, int size) { return state.destination; }
#define mp6_shadow_exec_size mp6_shadow_latched_size
#define Hu3DDrawPreInit() ((void)0)
#define GXSetCopyClear(...) ((void)0)
#define MTXPerspective(...) ((void)0)
#define GXSetProjection(...) ((void)0)
static void mp6_shadow_offscreen_begin(int side, int scale) {
    assert(!state.open);
    state.open = 1;
    state.side = side;
    state.scale = scale;
}
static void mp6_shadow_offscreen_end(void) {
    assert(state.open);
    state.open = 0;
    ++state.closes;
}
static void GXSetScissor(int left, int top, int width, int height) {
    assert(left == top && width == height);
    state.border = left;
    if (state.open) assert(width + 2 * left == state.side);
}
static void mp6_shadow_offscreen_scissor(int left, int top, int width, int height) {
    assert(state.open);
    GXSetScissor(left, top, width, height);
}
static void GXSetViewport(int x, int y, int width, int height, int near, int far) {
    assert(!x && !y && width == height && near == 0 && far == 1);
    if (state.open) assert(width == state.side);
    state.side = width;
}
static void GXSetTexCopySrc(int x, int y, int width, int height) {
    assert(!x && !y && width == state.side && height == state.side);
}
static void GXSetTexCopyDst(int width, int height, int format, BOOL supersampled) {
    assert(width == state.destination && height == width && format == GX_CTF_R8);
    assert(supersampled == (shadow.size <= 240));
}
static void GXCopyTex(void *buf, BOOL clear) {
    assert(buf == shadow.buf && clear);
    ++state.copies;
}
static void mp6_shadow_clear_efb(void) {
    assert(!state.open);
    ++state.clears;
}
static void run(int native, int size, int destination,
                int side, int border, int scale, int clears) {
    shadow.size = size;
    state.raster = native;
    state.destination = destination;
    state.side = state.border = state.scale = state.open = 0;
    state.closes = state.copies = state.clears = 0;
    s32 dataSize;
''' + prepare + r'''
    assert(state.open == (scale > 0));
''' + copy + r'''
    assert(!state.open && state.closes == (scale > 0));
    assert(state.side == side && state.border == border && state.scale == scale);
    assert(state.copies == native && state.clears == clears);
}
int main(void) {
    run(1, 192, 192, 384, 2, 0, 0);
    run(1, 192, 384, 384, 2, 0, 0);
    run(1, 192, 3072, 6144, 32, 16, 0);
    run(1, 480, 480, 480, 1, 0, 0);
    run(1, 480, 960, 960, 2, 2, 0);
    run(1, 480, 7680, 7680, 16, 16, 0);
    run(0, 192, 3072, 384, 2, 1, 0);
    run(0, 480, 7680, 480, 1, 1, 0);
    run(0, 480, 480, 480, 1, 0, 1);
    return 0;
}
'''
        self.run_native(harness)

    def test_empty_views_do_not_render_unused_maps_and_last_pass_clears(self):
        source = patched('src/game/hsfman.c')
        start = source.index('            shadowCameraNo = -1;')
        end = source.index('\n        }\n        if(NoSyncF', start)
        body = source[start:end]
        harness = r'''
#include <assert.h>
#include "mp6_shadow_quality.h"
#include "mp6_decomp_names.h"
typedef struct { float fov; int scissorW, scissorH; } Camera;
static Camera Hu3DCamera[HU3D_CAM_MAX];
static int Hu3DShadowBuf[HU3D_CAM_MAX], *Hu3DShadow, Hu3DCameraNo, lbl_802C01A4;
static int Hu3DShadowCamBit = 3, calls, ids[HU3D_CAM_MAX], clears[HU3D_CAM_MAX];
typedef int BOOL;
#define TRUE 1
#define FALSE 0
static void Hu3DShadowExec(int clear) {
    assert(Hu3DShadow == &Hu3DShadowBuf[Hu3DCameraNo]);
    ids[calls] = Hu3DCameraNo; clears[calls++] = clear;
}
static void schedule(void) {
    Camera *cameraP; int i, shadowCameraNo, cameraBit;
''' + body + r'''
}
int main(void) {
    for (int i=0;i<HU3D_CAM_MAX;++i) Hu3DCamera[i]=(Camera){-1,640,480};
    Hu3DCamera[0].fov=Hu3DCamera[1].fov=30;
    schedule();
    assert(calls==2 && ids[0]==0 && ids[1]==1 && !clears[0] && clears[1]);
    calls=0; Hu3DCamera[1].scissorW=0; schedule();
    assert(calls==1 && ids[0]==0 && clears[0]);
    calls=0; Hu3DCamera[0].scissorH=0; Hu3DCamera[1].scissorW=640; schedule();
    assert(calls==1 && ids[0]==1 && clears[0]);
    calls=0; Hu3DCamera[1].scissorW=0; schedule();
    assert(calls==2 && !clears[0] && clears[1]);
    calls=0; Hu3DCamera[0].scissorH=480; Hu3DShadowCamBit=2; schedule();
    assert(calls==1 && ids[0]==1 && clears[0]);
    return 0;
}
'''
        self.run_native(harness)

    def run_native(self, harness):
        with tempfile.TemporaryDirectory(dir=ROOT/'build') as temporary:
            root = Path(temporary)
            subject, exe = root/'shadow.c', root/'shadow.exe'
            subject.write_text(harness)
            result = subprocess.run([build.ZIG, 'cc', '-UNDEBUG', '-I'+str(ROOT/'include'),
                str(subject), '-o', str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
