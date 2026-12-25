/* Included inside the port's hsfdraw adaptation, after mp6_ao_foliage_draw.h.
 *
 * Depth of field focuses each pixel at the distance in the depth buffer. A
 * surface that blends without writing depth (glass, water, cutout cards: the
 * policy in mp6_ao_foreground_policy.h) leaves the distance of whatever is
 * behind it there, so a glass floor over far scenery was blurred as if it
 * were that scenery (m612). At the end of a camera that gets depth of field,
 * those surfaces are drawn once more, depth only, where they hide at least
 * half of what is behind them; the effect then reads their own distance.
 * Nothing is drawn while the effect is off, and the colour draw is unchanged. */
#include "mp6_build.h"
#include "mp6_ao_foreground_policy.h"

#ifndef MP6_HEADLESS_BUILD
/* src/hsf/mp6_ambient_occlusion.c: this camera gets depth of field at its end. */
extern unsigned char mp6DofSurfaceCamera[HU3D_CAM_MAX];
#define MP6_DOF_SURFACE_MAX 2048
typedef struct {
    HU3D_DRAW_OBJ draw;
    HSF_FACE *face;
    int batch, batches, camera;
} Mp6DofSurface;
static Mp6DofSurface mp6DofSurface[MP6_DOF_SURFACE_MAX];
static int mp6DofSurfaceCount, mp6DofSurfaceDrawing;
static long mp6DofSurfaceTick=-1;

static void mp6DofSurfaceRemember(HU3D_DRAW_OBJ *draw, HSF_FACE *face, int batch, int batches)
{
    /* Hu3DCameraNo is HU3D_CAM_MAX once Hu3DExec has run its cameras. */
    if ((unsigned)Hu3DCameraNo>=HU3D_CAM_MAX || !mp6DofSurfaceCamera[Hu3DCameraNo] ||
        mp6DofSurfaceDrawing || mp6AoFoliageDrawing || shadowModelDrawF) return;
    if (mp6DofSurfaceTick!=mp6_tick_count) {
        mp6DofSurfaceTick=mp6_tick_count; mp6DofSurfaceCount=0;
    }
    if (!mp6_ao_foreground_eligible(draw,face)) return;
    if (mp6DofSurfaceCount<MP6_DOF_SURFACE_MAX)
        mp6DofSurface[mp6DofSurfaceCount++]=(Mp6DofSurface){*draw,face,batch,batches,Hu3DCameraNo};
}

static void mp6DofSurfaceState(void)
{
    if (!mp6DofSurfaceDrawing) return;
    /* Original textures and TEV alpha; only the depth buffer is written, and
     * only where the surface is the larger part of the pixel. A fainter
     * surface, or the soft rim of one, keeps the distance behind it. */
    GXSetColorUpdate(GX_FALSE);
    GXSetAlphaUpdate(GX_FALSE);
    GXSetZMode(GX_TRUE,GX_LEQUAL,GX_TRUE);
    GXSetAlphaCompare(GX_GEQUAL,128,GX_AOP_AND,GX_GEQUAL,128);
}
#else
#define mp6DofSurfaceDrawing 0
#define mp6DofSurfaceRemember(draw,face,batch,batches) ((void)0)
#define mp6DofSurfaceState() ((void)0)
#endif

/* Camera end, after ambient occlusion has read the scene depth and before
 * depth of field reads it. enabled 0: only forget the camera's surfaces. */
void mp6_dof_surface_depth(int camera, int enabled)
{
#ifndef MP6_HEADLESS_BUILD
    if (mp6DofSurfaceTick!=mp6_tick_count) { mp6DofSurfaceCount=0; return; }
    int count=mp6DofSurfaceCount, found=0, kept=0;
    for (int i=0;i<count;i++) if (mp6DofSurface[i].camera==camera) found++;
    if (enabled && found) {
        u32 savedPoly=totalPolyCnt,savedMat=totalMatCnt,savedTex=totalTexCnt,savedCache=totalTexCacheCnt;
        HU3D_MODEL *lastModel=NULL;
        HSF_OBJECT *lastObject=NULL;
        mp6DofSurfaceDrawing=1;
        Hu3DCameraSet(camera,Hu3DCameraMtx);
        for (int i=0;i<count;i++) {
            Mp6DofSurface *saved=mp6DofSurface+i;
            HU3D_DRAW_OBJ *draw=&saved->draw;
            if (saved->camera!=camera) continue;
            Hu3DObjInfoP=draw->object->constData;
            DLBufStartP=Hu3DObjInfoP->dlBuf;
            DrawData=Hu3DObjInfoP->drawData;
            drawCnt=saved->batch;
            materialBak=PTR_INVALID;
            for (int t=0;t<8;t++) BmpPtrBak[t]=PTR_INVALID;
            shadingBak=vtxModeBak=-1;
            mp6HsfMatHookSettle();
            if (draw->model!=lastModel || draw->object!=lastObject) {
                int modelId=(int)(draw->model-Hu3DData);
                mp6_fi_capture_surface_begin(modelId,mp6_fi_object_index(modelId,draw->object));
                lastModel=draw->model; lastObject=draw->object;
            }
            mp6AoFoliageMatrices(draw);
            FaceDraw(draw,saved->face,saved->batches);
        }
        mp6_fi_capture_model_end();
        mp6HsfReplayFinish();
        mp6DofSurfaceDrawing=0;
        /* Leave what the colour draw of such a surface leaves. */
        GXSetColorUpdate(GX_TRUE);
        GXSetAlphaUpdate(GX_TRUE);
        GXSetZMode(GX_TRUE,GX_LEQUAL,GX_FALSE);
        GXSetAlphaCompare(GX_GEQUAL,1,GX_AOP_AND,GX_GEQUAL,1);
        materialBak=PTR_INVALID;
        for (int t=0;t<8;t++) BmpPtrBak[t]=PTR_INVALID;
        shadingBak=vtxModeBak=-1;
        totalPolyCnt=savedPoly; totalMatCnt=savedMat; totalTexCnt=savedTex; totalTexCacheCnt=savedCache;
    }
    for (int i=0;i<count;i++) if (mp6DofSurface[i].camera!=camera) mp6DofSurface[kept++]=mp6DofSurface[i];
    mp6DofSurfaceCount=kept;
#else
    (void)camera; (void)enabled;
#endif
}
