/* MP6 native port -- native renderer stage 1a: model geometry drawn resident.
 *
 * FaceDraw draws a model batch (or a run of same-material batches) by copying
 * its display list into the GX stream; Aurora then copies the vertex bytes
 * into the frame's vertex buffer and generates the triangle indices again on
 * every decode, every frame. Instead (MP6_NATIVE_MODELS=0 turns it off) the object's geometry
 * is instead converted once (include/mp6_native_mesh.h) and uploaded as
 * resident geometry (Aurora GX2ResidentCreate), and the batch is drawn with
 * one small GX2DrawResident command. Material state still reaches Aurora as
 * before, so the draw uses the same pipeline and uniforms.
 *
 * Batches of different vertex formats can share an object; indices count from
 * the start of each same-format segment, and a run never crosses one (its
 * batches share a material). Anything that does not fit draws through GX.
 *
 * Lifetime: an entry is keyed by the object's HSF_CONSTDATA and checked
 * against its display-list buffer and draw data. Releasing game memory that
 * holds the display lists retires the entry (mp6_native_models_released),
 * and a savestate restore retires all of them (mp6_native_models_reset). */
#include "mp6_exit.h"
#include "game/hsfformat.h"
#include "game/hu3d.h"
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
#include "game/object.h"
#include "game/gamework.h"
#include "mp6_ambient_occlusion.h"
#include "mp6_raytracing.h"
#endif
#include "mp6_native_mesh.h"
#include "mp6_boot.h"
#include "host.h" /* mp6_host_monotonic_ns */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef MP6_HEADLESS_BUILD
/* Aurora's resident geometry (third_party/aurora include/dolphin/gx/GXAurora.h;
 * this file is built from the shared list, without Aurora's include path). */
typedef struct {
    u32 attr;
    const void *data;
    u32 size;
} GX2ResidentArray;
u32 GX2ResidentCreate(const void *vertexBytes, u32 vertexSize, const u32 *indices, u32 indexCount,
                      const GX2ResidentArray *arrays, u32 arrayCount);
#ifdef _WIN32
u32 GX2ResidentCreateWithMsaa(const void *vertexBytes, u32 vertexSize, const u32 *indices, u32 indexCount,
                              const GX2ResidentArray *arrays, u32 arrayCount, u16 drawIndices, u16 begin, u16 end);
#endif
void GX2ResidentStats(unsigned long long *fromResidentArrays, unsigned long long *withStagedArrays);
void GX2ResidentRelease(u32 handle);
void GX2ResidentCollect(void);
void GX2DrawResident(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex, u32 indexCount);
#ifdef _WIN32
void GX2DrawResidentSamples(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex,
                            u32 indexCount);
void GX2DrawResidentRanges(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex,
                           u32 indexCount);
#endif
#endif

typedef struct {
    u32 vertexStart; /* the batch's segment start, bytes */
    u32 firstByte, vertexCount, stride;
    u32 firstIndex, indexCount;
} NativeBatch;

typedef struct {
    const HSF_CONSTDATA *key;
    const void *dlBuf;
    const HSF_DRAWDATA *drawData;
    u32 handle;     /* 0: could not be made resident, draw through GX */
    int batchCount;
    NativeBatch *batches;
    /* The mesh the object was converted from: a pass that grows it (new
     * vertex or face buffers) makes it convert again. */
    const void *vertexData, *faceData;
    int vertexCount, faceCount;
    float arrayScale;    /* widescreen scale at upload for a static margin */
    int withArrays;      /* its arrays were made resident (static, unedited) */
    long editCheckTick;  /* the tick its model was last asked about edits */
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    u8 sampleBatches;    /* leading batches that need separate MSAA coverage */
#endif
} NativeObject;

/* 0 for untouched arrays, the applied aspect scale for static extensions,
 * or a negative value for arrays that must be read live. */
float mp6_widescreen_array_scale(const HSF_DATA *hsf, const HSF_OBJECT *mesh);

#include "mp6_host_section.h"

#define NATIVE_TABLE 8192 /* power of two */
static NativeObject *s_table[NATIVE_TABLE];
static int s_enabled = -1;
static long s_lastTick = -1;

static int native_enabled(void)
{
#ifdef MP6_HEADLESS_BUILD
    return 0;
#else
    if (s_enabled < 0) {
        /* On unless MP6_NATIVE_MODELS=0. */
        const char *env = getenv("MP6_NATIVE_MODELS");
        s_enabled = env == NULL || env[0] != '0';
    }
    return s_enabled;
#endif
}

static unsigned slot_of(const void *key)
{
    uintptr_t h = (uintptr_t)key >> 4;
    h ^= h >> 13;
    h *= 0x9E3779B1u;
    return (unsigned)(h & (NATIVE_TABLE - 1));
}

/* The table's objects sorted by display-list address, so a release of game
 * memory finds the objects it retires by binary search instead of scanning
 * the whole table (scene changes free tens of thousands of blocks: the scan
 * was 120 ms of the game thread in a PC board session). */
static NativeObject *s_byAddr[NATIVE_TABLE];
static unsigned s_byAddrCount;

/* The first sorted entry whose display list is at or after p. */
static unsigned addr_lower(const void *p)
{
    unsigned lo = 0, hi = s_byAddrCount;
    while (lo < hi) {
        const unsigned mid = (lo + hi) / 2;
        if ((uintptr_t)s_byAddr[mid]->dlBuf < (uintptr_t)p) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}


static void addr_add(NativeObject *object)
{
    unsigned i;
    if (object == NULL || s_byAddrCount >= NATIVE_TABLE) return;
    i = addr_lower(object->dlBuf);
    memmove(&s_byAddr[i + 1], &s_byAddr[i], (s_byAddrCount - i) * sizeof(s_byAddr[0]));
    s_byAddr[i] = object;
    ++s_byAddrCount;
}

static void addr_remove(const NativeObject *object)
{
    for (unsigned i = addr_lower(object->dlBuf); i < s_byAddrCount; ++i) {
        if (s_byAddr[i] == object) {
            memmove(&s_byAddr[i], &s_byAddr[i + 1], (s_byAddrCount - i - 1) * sizeof(s_byAddr[0]));
            --s_byAddrCount;
            return;
        }
        if (s_byAddr[i]->dlBuf != object->dlBuf) return;
    }
}

static void object_free(NativeObject *object)
{
#ifndef MP6_HEADLESS_BUILD
    if (object->handle) GX2ResidentRelease(object->handle);
#endif
    free(object->batches);
    free(object);
}

/* Converts every batch of the object and makes the geometry resident. */
/* A model whose vertex arrays the game never rewrites: no envelope, cluster
 * or shape deformation. (Other writers are caught by their cache flushes, see
 * Aurora's resident.hpp.) */
static int static_arrays(const HSF_DATA *hsf)
{
    return hsf != NULL && hsf->cenvNum == 0 && hsf->clusterNum == 0 && hsf->shapeNum == 0;
}

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
/* Clean Team. The door, window trim and ladder rails can expose the
 * wall at shared edges. Identify the original runs once at upload. */
static u8 clean_team_sample_batches(const NativeObject *object, const HSF_OBJECT *obj)
{
    const NativeBatch *b = object->batches;
    if (!obj->name || object->batchCount < 1 || b[0].firstIndex != 0) return 0;
    if (object->batchCount == 1) {
        if (object->vertexCount == 458 && object->faceCount == 167 && b[0].indexCount == 1002 &&
            !strcmp(obj->name, "hasigo_aka"))
            return 1;
        if (object->vertexCount == 442 && object->faceCount == 159 && b[0].indexCount == 954 &&
            !strcmp(obj->name, "hasigo_ao"))
            return 1;
        return 0;
    }

    /* Only the first two material runs make up the doors and window trim.
     * The following batches differ between day and night. */
    if (object->batchCount != 12 || b[0].indexCount != 42 || b[1].firstIndex != 42 ||
        b[1].indexCount != 252 || b[2].firstIndex != 294 || b[3].firstIndex != 294 + b[2].indexCount ||
        strcmp(obj->name, "stage"))
        return 0;
    const int mat = obj->mesh.face->faces[0].mat & 0xfff;
    const u32 trim = b[2].indexCount + b[3].indexCount;
    if ((mat == 10 && object->vertexCount == 1041 && object->faceCount == 727 && trim == 2838) ||
        (mat == 6 && object->vertexCount == 1027 && object->faceCount == 715 && trim == 2778))
        return 4;
    return 0;
}

static u16 window_depth_run(const NativeObject *object, const HSF_OBJECT *obj)
{
    const NativeBatch *b = object->batches;
    if (object->batchCount != 2 || !obj->name || b[0].firstIndex != 0 || b[1].firstIndex != b[0].indexCount)
        return 0;
    const int mat = obj->mesh.face->faces[0].mat & 0xfff;
    /* Garden Grab. The night frame and its pane meet at a shared edge.
     * Both need their own depth before blending the visible samples. */
    if (mat == 15 && object->vertexCount == 46 && object->faceCount == 34 && b[0].indexCount == 72 &&
        b[1].indexCount == 60 && !strcmp(obj->name, "obj03_n_window"))
        return 132;
    if (mat == 13 && object->vertexCount == 220 && object->faceCount == 139 && b[0].indexCount == 24 &&
        b[1].indexCount == 786 && !strcmp(obj->name, "obj03_n_falame"))
        return 810;
    return 0;
}
#endif

static NativeObject *object_build(const HSF_OBJECT *objPtr, const HSF_DATA *hsf)
{
    const HSF_CONSTDATA *constData = objPtr->constData;
    const HSF_FACE *face = objPtr->mesh.face->faces;
    int remaining = objPtr->mesh.face->count;
    const HSF_DRAWDATA *data = constData->drawData;
    NativeObject *object = calloc(1, sizeof(*object));
    Mp6NativeMesh mesh = {0};
    s64 dlSize = 0;
    int count = 0;
    if (!object) return NULL;
    object->key = constData;
    object->dlBuf = constData->dlBuf;
    object->drawData = data;
    object->vertexData = objPtr->mesh.vertex ? objPtr->mesh.vertex->data : NULL;
    object->vertexCount = objPtr->mesh.vertex ? objPtr->mesh.vertex->count : 0;
    object->faceData = objPtr->mesh.face ? objPtr->mesh.face->data : NULL;
    object->faceCount = objPtr->mesh.face ? objPtr->mesh.face->count : 0;
    object->editCheckTick = -1; /* asked at its first draw */
    /* The batches the faces lead to, as MDObjMesh made them. */
    {
        const HSF_FACE *f = face;
        int left = remaining;
        while (left > 0) {
            const int type = f->type & 7;
            const int faces = type == 4 ? 1 : data[count].polyCnt;
            if (type < 2 || type > 4 || faces <= 0 || faces > left) break;
            if ((s64)data[count].dlOfs + data[count].dlSize > dlSize) dlSize = (s64)data[count].dlOfs + data[count].dlSize;
            f += faces;
            left -= faces;
            ++count;
        }
    }
    object->batchCount = count;
    object->batches = calloc((size_t)(count ? count : 1), sizeof(NativeBatch));
    if (!object->batches || count == 0 || constData->dlBuf == NULL) goto unfit;
    for (int batch = 0; batch < count; ++batch) {
        const int type = face->type & 7;
        const int faces = type == 4 ? 1 : data[batch].polyCnt;
        const HSF_MATERIAL *mat = &objPtr->mesh.material[face->mat & 0xFFF];
        const Mp6NativeBatchFormat format = {
            .nbt = (data[batch].flags & 2) != 0,
            .color = mat->vtxMode == 5,
            .st = mat->attrNum > 0,
        };
        if (data[batch].dlOfs < 0 || data[batch].dlSize <= 0 ||
            mp6_native_mesh_add_batch(&mesh, (const u8 *)constData->dlBuf + data[batch].dlOfs, (u32)data[batch].dlSize,
                                      format) != 0) {
            goto unfit;
        }
        face += faces;
    }
    {
        /* Indices from each same-format segment's first vertex. */
        u32 *indices = malloc((mesh.indexCount ? mesh.indexCount : 1) * sizeof(u32));
        /* The vertices again, each segment starting on a 4-byte boundary: the
         * GX vertex fetch addresses the buffer from a word-aligned start. */
        u8 *blob = malloc(mesh.byteCount + 4u * (size_t)count + 4u);
        size_t blobLen = 0;
        u32 segmentByte = 0, segmentCorner = 0, segmentStride = 0;
        if (!indices || !blob) {
            free(indices);
            free(blob);
            goto unfit;
        }
        for (int batch = 0; batch < count; ++batch) {
            const Mp6NativeBatch *b = &mesh.batches[batch];
            NativeBatch *out = &object->batches[batch];
            const size_t size = (size_t)b->cornerCount * b->stride;
            if (batch == 0 || b->stride != segmentStride) {
                while (blobLen % 4) blob[blobLen++] = 0;
                segmentByte = (u32)blobLen;
                segmentCorner = b->firstCorner;
                segmentStride = b->stride;
            }
            out->vertexStart = segmentByte;
            out->firstByte = (u32)blobLen;
            memcpy(blob + blobLen, mesh.bytes + b->firstByte, size);
            blobLen += size;
            out->vertexCount = b->cornerCount;
            out->stride = b->stride;
            out->firstIndex = b->firstIndex;
            out->indexCount = b->indexCount;
            for (u32 i = 0; i < b->indexCount; ++i) indices[b->firstIndex + i] = mesh.indices[b->firstIndex + i] - segmentCorner;
        }
#ifndef MP6_HEADLESS_BUILD
        {
            GX2ResidentArray arrays[4];
            u32 arrayCount = 0;
            /* A static margin only needs a new upload after a resize.
             * Deformed arrays and live in-place edits still use staging. */
            object->arrayScale = static_arrays(hsf) ? mp6_widescreen_array_scale(hsf, objPtr) : -1.0f;
            if (object->arrayScale >= 0) {
                const HSF_BUFFER *buffers[4] = {objPtr->mesh.vertex, objPtr->mesh.normal, objPtr->mesh.color,
                                                objPtr->mesh.st};
                const u32 attrs[4] = {GX_VA_POS, GX_VA_NRM, GX_VA_CLR0, GX_VA_TEX0};
                /* FaceDraw's formats: f32 xyz, s8 xyz (no envelope), rgba8, f32 st. */
                const u32 strides[4] = {12, 3, 4, 8};
                for (int i = 0; i < 4; ++i) {
                    if (buffers[i] && buffers[i]->data && buffers[i]->count > 0) {
                        arrays[arrayCount].attr = attrs[i];
                        arrays[arrayCount].data = buffers[i]->data;
                        arrays[arrayCount].size = (u32)buffers[i]->count * strides[i];
                        ++arrayCount;
                    }
                }
            }
            if (mesh.indexCount) {
#ifdef _WIN32
                object->sampleBatches = clean_team_sample_batches(object, objPtr);
                const u16 run = window_depth_run(object, objPtr);
                object->handle = GX2ResidentCreateWithMsaa(blob, (u32)blobLen, indices, (u32)mesh.indexCount,
                                                           arrays, arrayCount, run, 0, 0);
#else
                object->handle = GX2ResidentCreate(blob, (u32)blobLen, indices, (u32)mesh.indexCount, arrays, arrayCount);
#endif
            }
            object->withArrays = object->handle != 0 && arrayCount != 0;
        }
#endif
        free(indices);
        free(blob);
    }
    mp6_native_mesh_free(&mesh);
    if (object->handle) {
        return object;
    }
unfit:
    mp6_native_mesh_free(&mesh);
    object->handle = 0;
    return object; /* remembered as unfit so it is not converted again */
}

static int same_mesh(const NativeObject *object, const HSF_OBJECT *objPtr)
{
    const HSF_BUFFER *v = objPtr->mesh.vertex, *f = objPtr->mesh.face;
    return object->vertexData == (v ? v->data : NULL) && object->vertexCount == (v ? v->count : 0) &&
           object->faceData == (f ? f->data : NULL) && object->faceCount == (f ? f->count : 0);
}

/* An object whose arrays were made resident, of a model a widescreen pass has
 * edited since (asked once a tick). */
static int edited_since(NativeObject *object, const HSF_DATA *hsf, const HSF_OBJECT *objPtr)
{
    if (!object->withArrays || object->editCheckTick == mp6_tick_count) return 0;
    object->editCheckTick = mp6_tick_count;
    return object->arrayScale != mp6_widescreen_array_scale(hsf, objPtr);
}

static NativeObject *object_for(const HSF_OBJECT *objPtr, const HSF_DATA *hsf)
{
    const HSF_CONSTDATA *constData = objPtr->constData;
    unsigned slot = slot_of(constData);
    for (unsigned probe = 0; probe < NATIVE_TABLE; ++probe, slot = (slot + 1) & (NATIVE_TABLE - 1)) {
        NativeObject *object = s_table[slot];
        if (object == NULL) {
            object = object_build(objPtr, hsf);
            s_table[slot] = object;
            addr_add(object);
            return object;
        }
        if (object->key == constData) {
            if (object->dlBuf == constData->dlBuf && object->drawData == constData->drawData && same_mesh(object, objPtr) &&
                !edited_since(object, hsf, objPtr)) {
                return object;
            }
            /* The object was rebuilt in place, grown, or edited: start over. */
            addr_remove(object);
            object_free(object);
            s_table[slot] = object = object_build(objPtr, hsf);
            addr_add(object);
            return object;
        }
    }
    return NULL; /* table full */
}

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
/* Keep the coverage choice with this draw when a recorded frame is replayed. */
typedef enum { COVERAGE_DEFAULT, COVERAGE_SAMPLES, COVERAGE_RANGES, COVERAGE_SHORT_RANGES, COVERAGE_BATCHES } NativeCoverage;

static NativeCoverage resident_coverage(const HU3D_DRAW_OBJ *draw, int batch, u32 *triangleLimit)
{
    if (!draw->model) return COVERAGE_DEFAULT;
    const char *name = draw->object->name;
    switch (omcurovl) {
    case DLL_micquizohdedll:
        /* One changed sample in the hint can move an indirect lookup
         * from the blue sky to a white cloud. Include the reveal. */
        if (draw->model->layerNo == 0 || draw->model->layerNo == 6) return COVERAGE_SAMPLES;
        break;
    case DLL_m658dll:
        /* The rocket appears both on the launchpad and in the results. */
        if (draw->model->timingHook || (name && (!strcmp(name, "rocket") || !strcmp(name, "rocketa"))))
            return COVERAGE_SAMPLES;
        break;
    case DLL_w02dll:
        /* Keep the rail behind the turntable and the conveyor side
         * rail stable where they meet their supports. */
        if (name && (!strcmp(name, "sakuu1") || !strcmp(name, "m008"))) return COVERAGE_SAMPLES;
        /* The near spotlight crosses the striped turntable. Keep the
         * overlapping light separate on the second batch of the cone. */
        if (batch == 1 && name && !strcmp(name, "SPconeL1") && mp6_rt_active() &&
            mp6_coverage_depth_samples() == 4)
            return COVERAGE_SAMPLES;
        /* Both sides of the forklift meet the grille below the score. */
        if (name && (!strcmp(name, "FLl1") || !strcmp(name, "FLll1")) && mp6_coverage_depth_samples() == 4) {
            *triangleLimit = 24;
            return COVERAGE_SHORT_RANGES;
        }
        /* The floating orb's back shell lies under its question mark and glow. */
        if (name && !strcmp(name, "cp99.cm_bk") && mp6_rt_ao_active() && !mp6_rt_lighting_active())
            return COVERAGE_SAMPLES;
        break;
    case DLL_mdseldll:
        /* The cloud on the hill and the tips of the windmill share
         * samples with the surfaces behind them as the island turns. */
        if (name && (!strcmp(name, "mountain") || !strcmp(name, "hane")))
            return mp6_coverage_depth_samples() == 4 ? COVERAGE_SAMPLES : COVERAGE_RANGES;
        break;
    case DLL_m643dll:
        /* Jump the Gun. The gold wing shares a mesh with the starting platform. */
        if (name && !strcmp(name, "643back1")) return COVERAGE_RANGES;
        /* At night the narrow window frame meets the tower wall in
         * both views. Preserve the original edges between its strips. */
        if (name && !strcmp(name, "643back2") && GWMgNightFGet() == 1 && mp6_coverage_depth_samples() == 4)
            return COVERAGE_BATCHES;
        break;
    case DLL_m627dll:
        /* Ball Dozers. Blend the lane only into the samples the ball
         * leaves open. The purple border also meets the silver rail
         * partway through a pixel in both views. */
        if (name && ((batch < 3 && !strcmp(name, "stage_si5")) ||
                     (batch == 0 && !strcmp(name, "stage_si1"))) &&
            mp6_coverage_depth_samples() == 4)
            return COVERAGE_SAMPLES;
        /* Keep the grain behind the curved lip at the top of the
         * lane. The tunnel rim overlaps it in both camera views. */
        if (name && !strcmp(name, "stage_si13") && mp6_coverage_depth_samples() == 4)
            return batch == 0 || batch == 6 ? COVERAGE_SAMPLES : COVERAGE_RANGES;
        if (name && !strcmp(name, "stage_si7") && mp6_coverage_depth_samples() == 4)
            return COVERAGE_SAMPLES;
        /* The silver gate straddles the checkered line. Keep the gate
         * rails and their posts in the original drawing order. */
        if (name && !strcmp(name, "stage_si10") && mp6_coverage_depth_samples() == 4)
            return COVERAGE_BATCHES;
        /* The entrance stars overlap along their silver bevels. */
        if (name && !strcmp(name, "star")) return COVERAGE_RANGES;
        if (name && (!strcmp(name, "ball200cm") || !strcmp(name, "ball350cm"))) return COVERAGE_RANGES;
        break;
    case DLL_m671dll:
    case DLL_m677dll:
        /* Select the boss without changing the players on the same layer. */
        if (name && (!strcmp(name, "karada") || !strcmp(name, "atama") || !strcmp(name, "koura")))
            return COVERAGE_RANGES;
        break;
    case DLL_m669dll:
        /* Word Herd. Keep the caller and the lit cabin in the same night scene. */
        if (draw->model->layerNo == 0 && (draw->model->timingHook || (name && !strcmp(name, "maruyagoya"))) &&
            GWMgNightFGet() == 1)
            return COVERAGE_RANGES;
        break;
    case DLL_m606dll:
        /* The narrow yellow border meets the track in each split
         * view. Restore the original draw on the full-screen podium
         * so the pistons behind the winner keep their shared edge. */
        if (name && !strcmp(name, "obj71") && mp6_rt_ao_active() && !mp6_rt_lighting_active() &&
            mp6_coverage_depth_samples() == 4 && (unsigned)Hu3DCameraNo < HU3D_CAM_MAX &&
            Hu3DCamera[Hu3DCameraNo].scissorH > 0 && Hu3DCamera[Hu3DCameraNo].scissorH < 480) {
            *triangleLimit = 12;
            return COVERAGE_SHORT_RANGES;
        }
        break;
    case DLL_m608dll:
        /* Snow Whirled. Split the long rider meshes and the spectators'
         * heads at the edge of the stands. Small facial details keep
         * the same sample masks as the snowboards. */
        if ((draw->model->timingHook && draw->object->mesh.face && draw->object->mesh.face->count > 128) ||
            (name && !strcmp(name, "head")))
            return COVERAGE_RANGES;
        /* The wheel and support share an edge in both lighting variants. */
        if (draw->model->timingHook || (name && (!strcmp(name, "tettou") || !strcmp(name, "liftsityuuA") ||
                                                  !strcmp(name, "wheelbday") || !strcmp(name, "liftwheelbnight") ||
                                                  !strcmp(name, "snowboard_txt"))))
            return COVERAGE_SAMPLES;
        break;
    default:
        break;
    }
    return COVERAGE_DEFAULT;
}
#endif

int mp6NativeDrawRun(HU3D_DRAW_OBJ *drawObj, int batch, int batches, int omitRaster)
{
    const HSF_OBJECT *objPtr = drawObj->object;
    NativeObject *object;
    const NativeBatch *first, *last;
    u32 vertexCount = 0, indexCount = 0;
    if (!native_enabled() || omitRaster || batches <= 0 || objPtr == NULL || objPtr->constData == NULL) return 0;
#ifndef MP6_HEADLESS_BUILD
    if (s_lastTick != mp6_tick_count) {
        s_lastTick = mp6_tick_count;
        GX2ResidentCollect();
    }
#endif
    object = object_for(objPtr, drawObj->model ? drawObj->model->hsf : NULL);
    if (object == NULL || object->handle == 0 || batch < 0 || batch + batches > object->batchCount) {
        return 0;
    }
    first = &object->batches[batch];
    last = &object->batches[batch + batches - 1];
    for (int i = 0; i < batches; ++i) {
        const NativeBatch *b = &object->batches[batch + i];
        if (b->vertexStart != first->vertexStart) {
            return 0;
        }
        vertexCount += b->vertexCount;
        indexCount += b->indexCount;
    }
    (void)last;
    if (indexCount != 0) {
#ifndef MP6_HEADLESS_BUILD
#ifdef _WIN32
        u32 triangleLimit = 0;
        const NativeCoverage coverage =
            batch + batches <= object->sampleBatches && omcurovl == DLL_m645dll
                ? COVERAGE_SAMPLES
                : resident_coverage(drawObj, batch, &triangleLimit);
        if (coverage == COVERAGE_BATCHES) {
            /* The indices are relative to the shared vertex segment. Keep
             * its original base and only separate the index spans. */
            for (int i = 0; i < batches; ++i) {
                const NativeBatch *part = &object->batches[batch + i];
                if (!part->indexCount) continue;
                GX2DrawResident(object->handle, first->vertexStart, first->firstByte, vertexCount,
                                part->firstIndex, part->indexCount);
            }
        } else if (coverage == COVERAGE_SHORT_RANGES && triangleLimit) {
            /* Preserve index order on edges that fit inside one normal
             * 128-triangle range. Keep the split in the recorded draw. */
            const u32 chunk = triangleLimit * 3u;
            for (u32 i = 0; i < indexCount; i += chunk) {
                u32 count = indexCount - i;
                GX2DrawResident(object->handle, first->vertexStart, first->firstByte, vertexCount,
                                first->firstIndex + i, count < chunk ? count : chunk);
            }
        } else if (coverage == COVERAGE_RANGES) {
            GX2DrawResidentRanges(object->handle, first->vertexStart, first->firstByte, vertexCount,
                                  first->firstIndex, indexCount);
        } else if (coverage == COVERAGE_SAMPLES) {
            GX2DrawResidentSamples(object->handle, first->vertexStart, first->firstByte, vertexCount,
                                   first->firstIndex, indexCount);
        } else
#endif
        {
            GX2DrawResident(object->handle, first->vertexStart, first->firstByte, vertexCount, first->firstIndex,
                            indexCount);
        }
#endif
    }
    return 1;
}

/* hsfdraw.c's MDObjMesh, right after it built the object's display lists
 * (model load, behind the loading screen): convert and upload the object now,
 * so its first draw in play only looks it up. */
void mp6_native_models_prepare(const HSF_OBJECT *objPtr, const HSF_DATA *hsf)
{
    if (!native_enabled() || objPtr == NULL || objPtr->constData == NULL) return;
    (void)object_for(objPtr, hsf);
}

/* Game memory [start, end) was released: retire objects whose display lists
 * were in it. */
void mp6_native_models_released(const void *start, const void *end)
{
    if (s_enabled <= 0) return;
    {
        const unsigned lo = addr_lower(start), hi = addr_lower(end);
        for (unsigned i = lo; i < hi; ++i) {
            NativeObject *object = s_byAddr[i];
            unsigned slot = slot_of(object->key);
            unsigned probe = 0;
            while (s_table[slot] != object && probe++ < NATIVE_TABLE) slot = (slot + 1) & (NATIVE_TABLE - 1);
            object_free(object);
            if (s_table[slot] != object) continue; /* not in the table (cannot happen) */
            s_table[slot] = NULL;
            /* Open addressing: re-insert the rest of the cluster. */
            for (unsigned next = (slot + 1) & (NATIVE_TABLE - 1); s_table[next] != NULL;
                 next = (next + 1) & (NATIVE_TABLE - 1)) {
                NativeObject *moved = s_table[next];
                unsigned home = slot_of(moved->key);
                s_table[next] = NULL;
                while (s_table[home] != NULL) home = (home + 1) & (NATIVE_TABLE - 1);
                s_table[home] = moved;
            }
        }
        if (hi > lo) {
            memmove(&s_byAddr[lo], &s_byAddr[hi], (s_byAddrCount - hi) * sizeof(s_byAddr[0]));
            s_byAddrCount -= hi - lo;
        }
    }
}

/* A savestate restore: game memory now holds other objects at the same
 * addresses. */
void mp6_native_models_reset(void)
{
    for (unsigned slot = 0; slot < NATIVE_TABLE; ++slot) {
        if (s_table[slot]) object_free(s_table[slot]);
        s_table[slot] = NULL;
    }
    s_byAddrCount = 0;
}

/* -----------------------------------------------------------------------
 * Material records (on by default; MP6_NATIVE_MATERIALS=0 turns them off). FaceDraw's material block --
 * blend, channel colours, z mode, alpha compare, cull, and the builders
 * fn_80019EA8/fn_8001A7CC -- runs as before, but the material registers it
 * sets are kept out of the command stream: Aurora makes each distinct set a
 * record once (third_party/aurora lib/gx/material.hpp) and the stream carries
 * its handle. Texture loads, matrices and lights still go into the stream.
 * ----------------------------------------------------------------------- */
#ifndef MP6_HEADLESS_BUILD
void GX2MaterialBegin(void);
u32 GX2MaterialEnd(void);
void GX2MaterialStats(unsigned long long out[5]);
#endif

static int s_materials = -1;


int mp6NativeMaterialBegin(int hooked)
{
#ifdef MP6_HEADLESS_BUILD
    (void)hooked;
    return 0;
#else
    if (s_materials < 0) {
        /* On unless MP6_NATIVE_MATERIALS=0. */
        const char *env = getenv("MP6_NATIVE_MATERIALS");
        s_materials = env == NULL || env[0] != '0';
    }
    if (!s_materials || hooked) return 0;
    GX2MaterialBegin();
    return 1;
#endif
}

void mp6NativeMaterialEnd(int begun)
{
#ifndef MP6_HEADLESS_BUILD
    if (begun) (void)GX2MaterialEnd();
#else
    (void)begun;
#endif
}
