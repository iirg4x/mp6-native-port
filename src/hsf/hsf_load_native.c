/* Native HSF (3D model) deserializer (contract in include/mp6_hsf_native.h).
 *
 * FHDR_ and F<TYPE>_ offsets are the original 32-bit PPC layout of the
 * game/hsfformat.h structs (natural alignment, no packing), checked against the
 * unkNN field names, the disassembly's array strides (HSF_OBJECT 0x144,
 * HSF_ATTRIBUTE 0x84) and decoded disc files.
 *
 *   - The header is 21 {ofs, num} section descriptors after an 8-byte magic. A
 *     zero-count section's ofs is meaningless; everything else is addressed by
 *     explicit file offsets, exactly as game/hsfload.c follows them.
 *   - HSF_MESH.child/.shape/.cluster are indices into the symbol pool (a u32
 *     array), whose entries index the object/vertex/cluster arrays (SymAt).
 *   - Every object occupies a full 324-byte slot (16-byte header + the
 *     308-byte mesh/camera/light union).
 *   - Normals are packed S8 vectors, or floats when the model has cenv
 *     (skinning) data, matching hsfdraw's vertex format (LoadNormalArrays).
 *
 * Every section is built: motion (LoadMotion), cenv/cluster/shape/skeleton/
 * part/matrix, and mapAttr, which is the board's collision grid
 * (game/mapspace.c), not a material. */
#include "game/hsfformat.h"
#include "mp6_diag.h"
#include "host.h" /* mp6_host_monotonic_ns, MP6_HSF_PROFILE */
#include "mp6_name_index.h"
#include "game/memory.h"
#include "game/EnvelopeExec.h"
#include "be.h"
#include "mp6_shim_log.h"
#include "mp6_hsf_native.h"
#include "mp6_gxarray_registry.h"
#include "mp6_boot.h" /* mp6_heap_block_data_size -- exact preflight input extent */
#include "hsf_validate_internal.h"
#include "mp6_hsf_preflight.h"

#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* Debug switches, read once: getenv scans the whole environment under a
 * lock, and the loader asked per material, buffer and track (thousands of
 * times at a board start). */
#define MP6_HSF_VERBOSE_ON() 0
#define MP6_DL_DUMP_ON() 0

/* ==========================================================================
 * Section header (HSF_HEADER, file-original layout: magic[8] + 21x
 * {s32 ofs; s32 num;} = 176 bytes total). Order matches HSF_HEADER's own
 * field declaration order in game/hsfformat.h exactly.
 * ========================================================================== */
enum {
    FSEC_SCENE = 0, FSEC_COLOR, FSEC_MATERIAL, FSEC_ATTRIBUTE, FSEC_VERTEX,
    FSEC_NORMAL, FSEC_ST, FSEC_FACE, FSEC_OBJECT, FSEC_BITMAP, FSEC_PALETTE,
    FSEC_MOTION, FSEC_CENV, FSEC_SKELETON, FSEC_PART, FSEC_CLUSTER,
    FSEC_SHAPE, FSEC_MAPATTR, FSEC_MATRIX, FSEC_SYMBOL, FSEC_STRING,
    FSEC_COUNT
};

typedef struct { u32 ofs; s32 num; } FSection;
typedef struct { u8 magic[8]; FSection sec[FSEC_COUNT]; } FHeader;

#define FHDR_SIZE 0xB0

/* HSF_SCENE (file) -- 16 bytes: GXFogType(4) + fogStart(4) + fogEnd(4) + GXColor(4) */
#define FSCENE_FOGTYPE   0
#define FSCENE_FOGSTART  4
#define FSCENE_FOGEND    8
#define FSCENE_FOGCOLOR  12
#define FSCENE_SIZE      16

/* HSF_MATERIAL (file) -- 60 (0x3C) bytes */
#define FMAT_NAME         0
#define FMAT_PASS         8
#define FMAT_VTXMODE      10
#define FMAT_LITCOLOR     11
#define FMAT_COLOR        14
#define FMAT_SHADOWCOLOR  17
#define FMAT_HILITESCALE  20
#define FMAT_UNK18        24
#define FMAT_INVALPHA     28
#define FMAT_UNK20        32
#define FMAT_REFALPHA     40
#define FMAT_UNK2C        44
#define FMAT_FLAGS        48
#define FMAT_ATTRNUM      52
#define FMAT_ATTR         56
#define FMAT_SIZE         60

/* HSF_ATTRIBUTE (file) -- 132 (0x84) bytes */
#define FATTR_NAME        0
#define FATTR_ANIMWORKP   4
#define FATTR_UNK8        8
#define FATTR_KCOLOR      12
#define FATTR_UNK10       16
#define FATTR_NBTTPLVL    20
#define FATTR_UNK18       24
#define FATTR_UNK20       32
#define FATTR_UNK24       36
#define FATTR_SCALE       40
#define FATTR_TRANS       48
#define FATTR_UNK38       56
#define FATTR_WRAPS       100
#define FATTR_WRAPT       104
#define FATTR_UNK6C       108
#define FATTR_MAXLOD      120
#define FATTR_FLAG        124
#define FATTR_BITMAP      128
#define FATTR_SIZE        132

/* HSF_BUFFER (file) -- 12 bytes: name(4) count(4) data(4). Used for
 * vertex/normal/st/color/face section headers alike. */
#define FBUF_NAME  0
#define FBUF_COUNT 4
#define FBUF_DATA  8
#define FBUF_SIZE  12

/* HSF_FACE_INDEX (file) -- 8 bytes: vertex/normal/color/st, all s16 */
#define FFACEIDX_SIZE 8

/* HSF_FACE (file) -- 48 (0x30) bytes */
#define FFACE_TYPE        0
#define FFACE_MAT         2
#define FFACE_STRIP_INDEX 4    /* 3x HSF_FACE_INDEX = 24 bytes, [4,28) */
#define FFACE_STRIP_COUNT 28
#define FFACE_STRIP_DATA  32
#define FFACE_INDEX4      4    /* alt view: 4x HSF_FACE_INDEX = 32 bytes, [4,36) */
#define FFACE_NBT         36
#define FFACE_SIZE        48

/* HSF_BITMAP (file) -- 32 (0x20) bytes */
#define FBMP_NAME     0
#define FBMP_MAXLOD   4
#define FBMP_DATAFMT  8
#define FBMP_PIXSIZE  9
#define FBMP_SIZEX    10
#define FBMP_SIZEY    12
#define FBMP_PALSIZE  14
#define FBMP_TINT     16
#define FBMP_PALDATA  20
#define FBMP_UNK      24
#define FBMP_DATA     28
#define FBMP_SIZE     32

/* HSF_PALETTE (file) -- 16 bytes */
#define FPAL_NAME     0
#define FPAL_UNK      4
#define FPAL_PALSIZE  8
#define FPAL_DATA     12
#define FPAL_SIZE     16

/* HSF_OBJECT (file) -- 324 (0x144) bytes: 16-byte header + 308-byte mesh/
 * camera/light union. Confirmed against the real compiled disassembly's
 * own `mulli rX, rY, 0x144` object-array-indexing immediate. */
#define FOBJ_NAME       0
#define FOBJ_TYPE       4
#define FOBJ_CONSTDATA  8
#define FOBJ_FLAGS      12
#define FOBJ_MESH_BASE  16
#define FOBJ_SIZE       324

/* HSF_MESH (file), offsets relative to FOBJ_MESH_BASE -- 308 (0x134) bytes */
#define FMESH_PARENT            0
#define FMESH_CHILDNUM          4
#define FMESH_CHILD             8
#define FMESH_BASE_XFORM        12   /* HSF_TRANSFORM: pos(12) rot(12) scale(12) = 36 bytes */
#define FMESH_CURR_XFORM        48
#define FMESH_MESH_MIN          84   /* union: {min,max,baseMorph,morphWeight[33]} vs replica */
#define FMESH_MESH_MAX          96
#define FMESH_MESH_BASEMORPH    108
#define FMESH_MESH_MORPHWEIGHT  112  /* 33 floats = 132 bytes, [112,244) */
#define FMESH_REPLICA           84   /* same union slot as MESH_MIN */
#define FMESH_FACE              244
#define FMESH_VERTEX            248
#define FMESH_NORMAL            252
#define FMESH_COLOR             256
#define FMESH_ST                260
#define FMESH_MATERIAL          264
#define FMESH_ATTRIBUTE         268
#define FMESH_WRITENUM          272
#define FMESH_UNK121            273
#define FMESH_SHAPETYPE         274
#define FMESH_MATPASS           275
#define FMESH_SHAPENUM          276
#define FMESH_SHAPE             280
#define FMESH_CLUSTERNUM        284
#define FMESH_CLUSTER           288
#define FMESH_CENVNUM           292
#define FMESH_CENV              296
#define FMESH_VTXTOP             300
#define FMESH_NORMTOP            304
#define FMESH_SIZE               308

/* HSF_CAMERA (file), relative to FOBJ_MESH_BASE -- 40 bytes */
#define FCAM_POS     0
#define FCAM_TARGET  12
#define FCAM_UPROT   24
#define FCAM_FOV     28
#define FCAM_NEAR    32
#define FCAM_FAR     36

/* HSF_LIGHT (file), relative to FOBJ_MESH_BASE -- 44 bytes */
#define FLIGHT_POS        0
#define FLIGHT_TARGET     12
#define FLIGHT_TYPE       24
#define FLIGHT_R          25
#define FLIGHT_G          26
#define FLIGHT_B          27
#define FLIGHT_UNK2C      28
#define FLIGHT_REFDIST    32
#define FLIGHT_REFBRIGHT  36
#define FLIGHT_CUTOFF     40

/* HSF_MOTION (file) -- 16 bytes: name(4) numTracks(4) track(4, UNUSED --
 * see LoadMotion()'s own header comment) maxTime(4). Only fileMotion[0] is
 * ever processed, regardless of head.motion.num -- matches game/hsfload.c's
 * own MotionLoad() exactly (every model in this game has at most one
 * embedded motion; any further entries would be exactly as dead on real
 * hardware as they are here). */
#define FMOT_NAME        0
#define FMOT_NUMTRACKS   4
#define FMOT_MAXTIME     12
#define FMOT_SIZE        16

/* HSF_TRACK (file) -- 16 bytes. Several fields are file-format UNIONS whose
 * real meaning depends on the track's own `type` (mirrors HSF_TRACK's own C
 * union declaration, game/hsfformat.h) -- see LoadMotion()'s per-type
 * switch for exactly which interpretation applies when. */
#define FTRACK_TYPE       0   /* u8 */
#define FTRACK_START      1   /* u8 */
#define FTRACK_TARGET     2   /* u16 (aka s16 "cluster") -- 2 bytes */
#define FTRACK_UNION2     4   /* s32 clusterWeight, OR u16 index/s16 attrIdx + u16 channel/s16 morphWeight */
#define FTRACK_CURVETYPE  8   /* u16 */
#define FTRACK_NUMKEY     10  /* u16 (aka s16 "dataNum") */
#define FTRACK_DATA       12  /* 4 bytes: pool byte-offset (STEP/LINEAR/BEZIER/BITMAP), or the literal
                                * float value itself (CONST -- see ResolveTrackCurve's own comment) */
#define FTRACK_SIZE       16

/* Curve keyframe element strides -- file bytes only (native strides differ
 * for HSF_BITMAP_KEY, which carries a pointer; see ResolveTrackCurve). */
#define FCURVEKEY_STEP_SIZE   8   /* HSF_CONSTANT_KEY: float[2] {time,value} */
#define FCURVEKEY_LINEAR_SIZE 8   /* HSF_LINEAR_KEY: float[2] {time,value} */
#define FCURVEKEY_BEZIER_SIZE 16  /* HSF_BEZIER_KEY: float[4] {time,value,outTangent,inTangent} */
#define FCURVEKEY_BITMAP_SIZE 8   /* file: float time(4) + s32 bitmap-index(4) */

/* ==========================================================================
 * Deform/skinning section file layouts. All derived the same way as every
 * other section (game/hsfload.c's own in-place loaders + cross-checked
 * field-by-field), and all cross-validated by hand against the struct field
 * order in game/hsfformat.h under the same natural-alignment rules this
 * file's top-of-file note already established.
 * ========================================================================== */

/* HSF_PART (file) -- 12 bytes. name(4, string ofs) num(4) vertex(4, a u16-
 * ELEMENT index into the shared part-vertex pool that sits right after all
 * the part headers). Matches game/hsfload.c's PartLoad() exactly. */
#define FPART_NAME    0
#define FPART_NUM     4
#define FPART_VERTEX  8
#define FPART_SIZE    12

/* HSF_CLUSTER (file) -- 160 (0xA0) bytes. Confirmed against game/hsfload.c's
 * ClusterLoad() field-by-field. name[0]/name[1]/targetName are string ofs;
 * part is an index (SearchPartPtr); vertex is a SYMBOL-POOL index (like
 * HSF_MESH.child/.shape) whose pool entries are vertex-buffer indices. */
#define FCLU_NAME0       0
#define FCLU_NAME1       4
#define FCLU_TARGETNAME  8   /* string ofs on disk; ClusterAdjustObject() overwrites it in place
                              * with the resolved object index at model-create time -- see LoadCluster */
#define FCLU_PART        12
#define FCLU_INDEX       16  /* float, runtime-updated by cluster motion -- 0 on a fresh file */
#define FCLU_WEIGHT      20  /* float[32] = 128 bytes, [20,148); runtime-updated */
#define FCLU_ADJUSTED    148 /* u8, MUST start 0 (ClusterAdjustObject's own "already resolved" flag) */
#define FCLU_UNK95       149
#define FCLU_TYPE        150 /* u16 */
#define FCLU_VERTEXNUM   152 /* u32 */
#define FCLU_VERTEX      156 /* symbol-pool index */
#define FCLU_SIZE        160

/* HSF_SHAPE (file) -- 12 bytes. name(4) num16[2](2x u16 -> vertexNum in
 * num16[1]) vertex(4, symbol-pool index). Matches ShapeLoad(). */
#define FSHP_NAME    0
#define FSHP_NUM16   4   /* 2x u16 */
#define FSHP_VERTEX  8
#define FSHP_SIZE    12

/* HSF_MAPATTR, 24 bytes: the board's wall/floor collision grid, read only by
 * game/mapspace.c. A float bounding box plus `data`, a u16-element index into
 * the shared polygon pool after the headers, and dataLen (MapWallCheck's loop
 * bound). */
#define FMAPATTR_MINX     0
#define FMAPATTR_MINZ     4
#define FMAPATTR_MAXX     8
#define FMAPATTR_MAXZ     12
#define FMAPATTR_DATA     16  /* u16-element index into the shared pool, see this section's own comment */
#define FMAPATTR_DATALEN  20  /* u32, real/consumed -- see this section's own comment */
#define FMAPATTR_SIZE     24

/* HSF_SKELETON (file) -- 40 bytes: name(4, string ofs) + HSF_TRANSFORM(36:
 * pos(12) rot(12) scale(12)). Matches SkeletonLoad(). */
#define FSKEL_NAME       0
#define FSKEL_TRANSFORM  4
#define FSKEL_SIZE       40

/* HSF_CENV (file) -- 36 bytes. singleData/dualData/multiData are BYTE offsets
 * into the cenv data pool (which starts right after all the cenv headers);
 * counts are plain u32. name is a string ofs. Matches CenvLoad() pass 1. */
#define FCENV_NAME        0
#define FCENV_SINGLEDATA  4
#define FCENV_DUALDATA    8
#define FCENV_MULTIDATA   12
#define FCENV_SINGLECOUNT 16
#define FCENV_DUALCOUNT   20
#define FCENV_MULTICOUNT  24
#define FCENV_VTXCOUNT    28
#define FCENV_COPYCOUNT   32
#define FCENV_SIZE        36

/* HSF_CENV_SINGLE (file) -- 12 bytes: target(u32) pos(u16) posNum(u16)
 * normal(u16) normalNum(u16). No pointers -- pure in-place copy in CenvLoad. */
#define FCSINGLE_TARGET    0
#define FCSINGLE_POS       4
#define FCSINGLE_POSNUM    6
#define FCSINGLE_NORMAL    8
#define FCSINGLE_NORMALNUM 10
#define FCSINGLE_SIZE      12

/* HSF_CENV_DUAL (file) -- 16 bytes: target1(u32) target2(u32) weightNum(u32)
 * weight(4, BYTE offset into the weight pool that sits after all the single/
 * dual/multi arrays). Matches CenvLoad()'s dual resolution. */
#define FCDUAL_TARGET1   0
#define FCDUAL_TARGET2   4
#define FCDUAL_WEIGHTNUM 8
#define FCDUAL_WEIGHT    12
#define FCDUAL_SIZE      16

/* HSF_CENV_DUAL_WEIGHT (file) -- 12 bytes: weight(float) pos(u16) posNum(u16)
 * normal(u16) normalNum(u16). */
#define FCDW_WEIGHT    0
#define FCDW_POS       4
#define FCDW_POSNUM    6
#define FCDW_NORMAL    8
#define FCDW_NORMALNUM 10
#define FCDW_SIZE      12

/* HSF_CENV_MULTI (file) -- 16 bytes: weightNum(u32) pos(u16) posNum(u16)
 * normal(u16) normalNum(u16) weight(4, BYTE offset into weight pool). */
#define FCMULTI_WEIGHTNUM 0
#define FCMULTI_POS       4
#define FCMULTI_POSNUM    6
#define FCMULTI_NORMAL    8
#define FCMULTI_NORMALNUM 10
#define FCMULTI_WEIGHT    12
#define FCMULTI_SIZE      16

/* HSF_CENV_MULTI_WEIGHT (file) -- 8 bytes: target(u32) value(float). */
#define FCMW_TARGET 0
#define FCMW_VALUE  4
#define FCMW_SIZE   8

/* HSF_MATRIX (file) -- a single 12-byte header (base_idx(u32) count(u32)
 * data(4, ignored)) immediately followed by `count` many Mtx (48 bytes each,
 * float[3][4]). MatrixLoad() reads exactly one header and points .data right
 * past it; the Mtx bytes themselves are placeholder space InitEnvelope()
 * fills at runtime (SetMtx/SetRevMtx), never read from disk. */
#define FMTX_BASEIDX  0
#define FMTX_COUNT    4
#define FMTX_HDR_SIZE 12
#define FMTX_MTX_SIZE 48

/* ==========================================================================
 * Small byte-swapped read helpers
 * ========================================================================== */

static HuVecF ReadVecF(const u8 *p)
{
    HuVecF v;
    v.x = bef32(p + 0);
    v.y = bef32(p + 4);
    v.z = bef32(p + 8);
    return v;
}

static HuVec2f ReadVec2f(const u8 *p)
{
    HuVec2f v;
    v.x = bef32(p + 0);
    v.y = bef32(p + 4);
    return v;
}

static HSF_TRANSFORM ReadTransform(const u8 *p)
{
    HSF_TRANSFORM t;
    t.pos = ReadVecF(p + 0);
    t.rot = ReadVecF(p + 12);
    t.scale = ReadVecF(p + 24);
    return t;
}

static void ReadHeader(const u8 *base, FHeader *h)
{
    int i;
    memcpy(h->magic, base, 8);
    for (i = 0; i < FSEC_COUNT; i++) {
        u32 off = 8 + (u32)i * 8;
        h->sec[i].ofs = be32(base + off);
        h->sec[i].num = (s32)be32(base + off + 4);
    }
}

/* Load context: the file, its header and every native array built so far, so
 * later sections resolve cross-references to native pointers (hsfload.c's
 * Model/vtxtop/ClusterTop globals as one struct). */
typedef struct {
    const u8 *base;
    size_t fileSize; /* exact validated logical length, excluding allocator padding */
    FHeader h;

    HSF_SCENE     *scene;      s32 sceneNum;
    HSF_PALETTE   *palette;    s32 paletteNum;
    HSF_BITMAP    *bitmap;     s32 bitmapNum;
    HSF_MATERIAL  *material;   s32 materialNum;
    HSF_ATTRIBUTE *attribute;  s32 attributeNum;
    HSF_BUFFER    *vertex;     s32 vertexNum;
    HSF_BUFFER    *normal;     s32 normalNum;
    HSF_BUFFER    *st;         s32 stNum;
    HSF_BUFFER    *color;      s32 colorNum;
    HSF_BUFFER    *face;       s32 faceNum;
    HSF_OBJECT    *object;     s32 objectNum;
    HSF_OBJECT    *root;

    /* motionNum mirrors game/hsfload.c's own MotionLoad() quirk exactly --
     * it's fileMotion[0].numTracks, NOT head.motion.num -- see
     * LoadMotion()'s own header comment. */
    HSF_MOTION    *motion;    s32 motionNum;

    /* Deform/skinning sections. */
    HSF_PART      *part;      s32 partNum;
    HSF_CLUSTER   *cluster;   s32 clusterNum;
    HSF_SHAPE     *shape;     s32 shapeNum;
    HSF_CENV      *cenv;      s32 cenvNum;
    HSF_SKELETON  *skeleton;  s32 skeletonNum;
    HSF_MATRIX    *matrix;    s32 matrixNum;

    /* The board-collision section -- see LoadMapAttr()'s own header
     * comment for why this is NOT rendering data. */
    HSF_MAPATTR   *mapAttr;   s32 mapAttrNum;

    BOOL normalIsFloat;   /* see LoadNormalArrays()'s own comment */

    /* Tag for every HEAP_MODEL sub-allocation: (u32)hsf, the value Hu3DModelCreate
         * later uses as modelP->mallocNo, so Hu3DModelKill's bulk free reclaims them
         * (an untagged allocation defaults to -256 and leaks). Set before the first
         * sub-allocation. The outer HSF_DATA is freed separately and stays
         * untagged. */
    u32 mallocTag;

} LoadCtx;

/* Keep the standalone preflight's conservative native-allocation strides
 * mechanically tied to this ABI. */
_Static_assert(sizeof(HSF_FACE) <= 64, "update HSF face preflight stride");
_Static_assert(sizeof(HSF_TRACK) <= 32, "update HSF track preflight stride");
_Static_assert(sizeof(HSF_CENV_DUAL) <= 32, "update HSF dual preflight stride");
_Static_assert(sizeof(HSF_CENV_MULTI) <= 32, "update HSF multi preflight stride");
_Static_assert(sizeof(HSF_CENV_MULTI_WEIGHT) <= 16,
               "update HSF multi-weight preflight stride");

/* HuMemDirectMallocNum can return NULL for a legitimate exhausted heap (and
 * rejects an overflowing/negative s32 request).  Continuing into the dozens
 * of immediate memset/memcpy calls below would turn that recoverable resource
 * failure into a wild write.  Preflight proves every requested size fits s32;
 * an actual OOM is process-fatal because a partially-built model cannot be
 * rolled back safely through the game's tag allocator. */
static void *HsfCheckedMallocNum(HEAPID heap, s32 size, u32 tag,
                                 const char *where)
{
    void *p;
    if (size <= 0) {
        fprintf(stderr, "[FATAL] HSF allocation size invalid in %s: %d\n",
                where, (int)size);
        fflush(stderr);
        _Exit(EXIT_FAILURE);
    }
    p = HuMemDirectMallocNum(heap, size, tag);
    if (p == NULL) {
        fprintf(stderr, "[FATAL] HSF allocation failed in %s: %d bytes\n",
                where, (int)size);
        fflush(stderr);
        _Exit(EXIT_FAILURE);
    }
    return p;
}

/* Keep the check structurally inseparable from every allocation in this TU,
 * including future loader additions.  The helper itself is defined before
 * this macro, so its call still reaches the real allocator. */
#define HuMemDirectMallocNum(heap, size, tag) \
    HsfCheckedMallocNum((heap), (size), (tag), __func__)

static HSF_DATA *MakeInertHSF(const u8 *base, size_t readable)
{
    HSF_DATA *hsf = (HSF_DATA *)HuMemDirectMallocNum(
        HEAP_MODEL, (s32)sizeof(HSF_DATA), 0);
    HSF_OBJECT *root;
    memset(hsf, 0, sizeof(*hsf));
    root = (HSF_OBJECT *)HuMemDirectMallocNum(
        HEAP_MODEL, (s32)sizeof(HSF_OBJECT), mp6_heap_pointer_tag(hsf));
    memset(root, 0, sizeof(*root));
    root->type = HSF_OBJ_ROOT;
    root->name = "";
    hsf->root = root;
    hsf->object = root;
    hsf->objectNum = 0;
    if (base != NULL && readable >= sizeof(hsf->magic)) {
        memcpy(hsf->magic, base, sizeof(hsf->magic));
    }
    return hsf;
}

/* Strings need no conversion at all (plain NUL-terminated bytes, no
 * endianness, no pointer-width issue) -- point straight into the original
 * file image, exactly like the original in-place loader's own GetString()
 * (`&StringTable[*strOfs]`). Safe forever: `data` is never freed by this
 * port either, matching the original's "the file buffer becomes part of
 * the live model" contract (see mp6_hsf_native.h). */
static char *GetStr(const LoadCtx *ctx, u32 strOfs)
{
    u32 strBytes = (u32)ctx->h.sec[FSEC_STRING].num;
    const u8 *p;
    if (strOfs >= strBytes) return NULL;
    p = ctx->base + ctx->h.sec[FSEC_STRING].ofs + strOfs;
    if (memchr(p, 0, (size_t)(strBytes - strOfs)) == NULL) return NULL;
    return (char *)p;
}

/* Motion track names use a 16-bit string offset, unlike other sections
 * (hsfload.c GetMotionString; its DicStringTable branch is dead and skipped). */
static char *GetMotionStr(const LoadCtx *ctx, u16 strOfs)
{
    return GetStr(ctx, (u32)strOfs);
}

/* Symbol pool: a flat array of raw u32 (BE) indices -- see this file's own
 * top-of-file note on HSF_MESH.child/.shape/.cluster. */
static u32 SymAt(const LoadCtx *ctx, u32 idx)
{
    return be32(ctx->base + ctx->h.sec[FSEC_SYMBOL].ofs + idx * 4);
}

/* TRUE when symbol-pool slice [idx, idx + count) is inside the pool (num
 * counts u32 entries). Only the per-mesh shape slice needs this here; the
 * preflight already proves every other slice. */
static BOOL SymSliceInPool(const LoadCtx *ctx, u32 idx, u32 count)
{
    u32 total;
    if (ctx->h.sec[FSEC_SYMBOL].num <= 0) return FALSE;
    total = (u32)ctx->h.sec[FSEC_SYMBOL].num;
    return idx <= total && count <= total - idx;
}

/* Forward-declared here because LoadObjects (which resolves each mesh's
 * cenv pointer) is defined above LoadCenv/FindCenvById. */
static HSF_CENV *FindCenvById(const LoadCtx *ctx, s32 id);

/* ==========================================================================
 * Palette (must load before Bitmap -- BitmapLoad resolves each bitmap's
 * palette by index).
 * ========================================================================== */
static void LoadPalettes(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_PALETTE].num;
    const u8 *secBase;
    HSF_PALETTE *out;
    s32 i;

    ctx->paletteNum = 0;
    ctx->palette = NULL;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_PALETTE].ofs;
    out = (HSF_PALETTE *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_PALETTE) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_PALETTE) * (u32)num);

    /* First publish each declared entry count.  The field is temporarily
     * also used as the required copy count, then restored below. */
    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FPAL_SIZE;
        u32 nameOfs = be32(rec + FPAL_NAME);
        s32 palSize = (s32)be32(rec + FPAL_PALSIZE);
        out[i].name = GetStr(ctx, nameOfs);
        out[i].palSize = (u32)palSize;
    }

    /* CI_IA8 bitmaps contain a second TLUT bank at the next 16-entry
     * boundary.  The legacy in-place loader exposed both because its
     * pointer addressed the complete raw pool.  A native copy of only the
     * palette record's declared first-bank count makes hsfdraw.c's TL32
     * lookup read past the allocation.  Scan the already-preflighted bitmap
     * records once and enlarge only the referenced palette copies. */
    {
        s32 bitmapNum = ctx->h.sec[FSEC_BITMAP].num;
        const u8 *bitmapBase = ctx->base + ctx->h.sec[FSEC_BITMAP].ofs;
        s32 bitmap;
        for (bitmap = 0; bitmap < bitmapNum; ++bitmap) {
            const u8 *rec = bitmapBase + (u32)bitmap * FBMP_SIZE;
            if (rec[FBMP_DATAFMT] == HSF_BMPFMT_CI_IA8) {
                s32 palId = (s32)be32(rec + FBMP_PALDATA);
                u32 first = (u32)be16(rec + FBMP_PALSIZE);
                u32 required = ((first + 15u) & ~15u) + first;
                if (out[palId].palSize < required) {
                    out[palId].palSize = required;
                }
            }
        }
    }

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FPAL_SIZE;
        const u8 *poolBase = secBase + (u32)num * FPAL_SIZE;
        s32 declaredSize = (s32)be32(rec + FPAL_PALSIZE);
        u32 copySize = out[i].palSize;
        u32 dataOfs = be32(rec + FPAL_DATA);
        u16 *data = NULL;

        if (copySize > 0) {
            /* TLUT entries go to the GPU raw and big-endian, like texel bytes; swapping
                         * them inverts alpha. Never be16 this data. */
            data = (u16 *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(u16) * copySize), ctx->mallocTag);
            memcpy(data, poolBase + dataOfs, sizeof(u16) * copySize);
        }
        out[i].palSize = (u32)declaredSize;
        out[i].data = data;
    }
    ctx->palette = out;
    ctx->paletteNum = num;
}

static HSF_PALETTE *FindPaletteById(const LoadCtx *ctx, s32 id)
{
    if (id < 0 || id >= ctx->paletteNum) return NULL;
    return &ctx->palette[id];
}

/* ==========================================================================
 * Bitmap (needs Palette already loaded).
 * ========================================================================== */

static void LoadBitmaps(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_BITMAP].num;
    const u8 *secBase;
    HSF_BITMAP *out;
    u32 *mipLevels;
    s32 i;

    ctx->bitmapNum = 0;
    ctx->bitmap = NULL;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_BITMAP].ofs;
    out = (HSF_BITMAP *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_BITMAP) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_BITMAP) * (u32)num);

    /* The bitmap field counts levels; mipmapped attributes supply an
     * inclusive max LOD and may request more of the same shared bitmap.
     * Resolve once in O(bitmaps + attributes), not during frame rendering. */
    mipLevels = (u32 *)HuMemDirectMallocNum(HEAP_HEAP, (s32)(sizeof(u32) * (u32)num), ctx->mallocTag);
    for (i = 0; i < num; ++i) {
        u32 count = be32(secBase + (u32)i * FBMP_SIZE + FBMP_MAXLOD);
        mipLevels[i] = count > 0 ? count - 1 : 0;
    }
    for (i = 0; i < ctx->h.sec[FSEC_ATTRIBUTE].num; ++i) {
        const u8 *attr = ctx->base + ctx->h.sec[FSEC_ATTRIBUTE].ofs + (u32)i * FATTR_SIZE;
        s32 bitmap = (s32)be32(attr + FATTR_BITMAP);
        u32 lod = be32(attr + FATTR_MAXLOD);
        if (bitmap >= 0 && (be32(attr + FATTR_FLAG) & HSF_FLAG_MIPMAP)
                && lod > mipLevels[bitmap]) {
            mipLevels[bitmap] = lod;
        }
    }

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FBMP_SIZE;
        const u8 *poolBase = secBase + (u32)num * FBMP_SIZE;
        u32 nameOfs = be32(rec + FBMP_NAME);
        s16 sizeX = (s16)be16(rec + FBMP_SIZEX);
        s16 sizeY = (s16)be16(rec + FBMP_SIZEY);
        u8 pixSize = rec[FBMP_PIXSIZE];
        s32 palId = (s32)be32(rec + FBMP_PALDATA);  /* raw slot re-purposed as a palette INDEX
                                                      * (-1 == none), matching SearchPalettePtr's
                                                      * own -1 sentinel convention. */
        u32 dataOfs = be32(rec + FBMP_DATA);
        HSF_PALETTE *pal;
        uint64_t chainBytes = 0;
        u32 pixelBytes;

        out[i].name = GetStr(ctx, nameOfs);
        out[i].maxLod = be32(rec + FBMP_MAXLOD);
        out[i].dataFmt = rec[FBMP_DATAFMT];
        out[i].pixSize = pixSize;
        out[i].sizeX = sizeX;
        out[i].sizeY = sizeY;
        out[i].palSize = (s16)be16(rec + FBMP_PALSIZE);
        out[i].tint.r = rec[FBMP_TINT + 0];
        out[i].tint.g = rec[FBMP_TINT + 1];
        out[i].tint.b = rec[FBMP_TINT + 2];
        out[i].tint.a = rec[FBMP_TINT + 3];
        out[i].unk = be32(rec + FBMP_UNK);

        pal = FindPaletteById(ctx, palId);
        out[i].palData = pal ? pal->data : NULL;

        /* Texels are GX-native bytes Aurora reads unchanged. The byte count includes
                 * every tile-aligned mip level the bitmap or its attributes ask for, or
                 * distant scenery samples neighbouring memory. Some bitmaps are truncated
                 * at EOF (actman "test09a" by 1,800 bytes, ishi "testPic" by 222); the copy
                 * is bounded by the extent the preflight established and the missing tail
                 * zero-padded, like tools/mp6scene/mp6_hsf.py. */
        (void)mp6_hsf_v_bitmap_chain_bytes(out[i].dataFmt, pixSize,
                    (u16)sizeX, (u16)sizeY, mipLevels[i], &chainBytes);
        pixelBytes = (u32)chainBytes; /* preflight proved the complete allocation */
        /* Texels are used in place in the file buffer (which lives as long as the
                 * model), as on the GameCube. That keeps the GameCube's neighbours: m613
                 * writes up to 128 KB past a 4-bit texture, harmlessly into the next one,
                 * but into a heap header when each bitmap had its own copy. Only a
                 * truncated chain gets a zero-padded copy. */
        if (pixelBytes > 0 && (uint64_t)(poolBase - ctx->base) + dataOfs + pixelBytes <= ctx->fileSize) {
            out[i].data = (void *)(poolBase + dataOfs);
        } else if (pixelBytes > 0) {
            u8 *pixels = (u8 *)HuMemDirectMallocNum(HEAP_MODEL, (s32)pixelBytes, ctx->mallocTag);
            size_t avail = ctx->fileSize;
            u32 srcOfs = (u32)(poolBase - ctx->base) + dataOfs;
            u32 copyN;
            copyN = ((size_t)srcOfs >= avail) ? 0
                  : ((size_t)pixelBytes <= avail - (size_t)srcOfs) ? pixelBytes
                                                                  : (u32)(avail - (size_t)srcOfs);
            if (copyN < pixelBytes) {
                memset(pixels + copyN, 0, pixelBytes - copyN);
            }
            if (copyN > 0) {
                memcpy(pixels, poolBase + dataOfs, copyN);
            }
            out[i].data = pixels;
        } else {
            out[i].data = NULL;
        }
    }
    HuMemDirectFree(mipLevels);
    ctx->bitmap = out;
    ctx->bitmapNum = num;
}

/* ==========================================================================
 * Material.
 * ========================================================================== */
static void LoadMaterials(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_MATERIAL].num;
    const u8 *secBase;
    HSF_MATERIAL *out;
    s32 i, j;

    ctx->materialNum = 0;
    ctx->material = NULL;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_MATERIAL].ofs;
    out = (HSF_MATERIAL *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_MATERIAL) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_MATERIAL) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FMAT_SIZE;
        u32 nameOfs = be32(rec + FMAT_NAME);
        u32 attrNum = be32(rec + FMAT_ATTRNUM);
        u32 attrPoolIdx = be32(rec + FMAT_ATTR);
        s32 *attrArr = NULL;

        out[i].name = GetStr(ctx, nameOfs);
        out[i].pass = be16(rec + FMAT_PASS);
        out[i].vtxMode = rec[FMAT_VTXMODE];
        out[i].litColor[0] = rec[FMAT_LITCOLOR + 0];
        out[i].litColor[1] = rec[FMAT_LITCOLOR + 1];
        out[i].litColor[2] = rec[FMAT_LITCOLOR + 2];
        out[i].color[0] = rec[FMAT_COLOR + 0];
        out[i].color[1] = rec[FMAT_COLOR + 1];
        out[i].color[2] = rec[FMAT_COLOR + 2];
        out[i].shadowColor[0] = rec[FMAT_SHADOWCOLOR + 0];
        out[i].shadowColor[1] = rec[FMAT_SHADOWCOLOR + 1];
        out[i].shadowColor[2] = rec[FMAT_SHADOWCOLOR + 2];
        out[i].hiliteScale = bef32(rec + FMAT_HILITESCALE);
        out[i].unk18 = bef32(rec + FMAT_UNK18);
        out[i].invAlpha = bef32(rec + FMAT_INVALPHA);
        out[i].unk20[0] = bef32(rec + FMAT_UNK20 + 0);
        out[i].unk20[1] = bef32(rec + FMAT_UNK20 + 4);
        out[i].refAlpha = bef32(rec + FMAT_REFALPHA);
        out[i].unk2C = bef32(rec + FMAT_UNK2C);
        out[i].flags = be32(rec + FMAT_FLAGS);
        out[i].attrNum = attrNum;

        if (attrNum > 0) {
            attrArr = (s32 *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(s32) * attrNum), ctx->mallocTag);
            for (j = 0; j < (s32)attrNum; j++) {
                attrArr[j] = (s32)SymAt(ctx, attrPoolIdx + (u32)j);
            }
        }
        out[i].attr = attrArr;
    }
    ctx->material = out;
    ctx->materialNum = num;
}

/* ==========================================================================
 * Attribute (needs Bitmap already loaded).
 * ========================================================================== */
static void LoadAttributes(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_ATTRIBUTE].num;
    const u8 *secBase;
    HSF_ATTRIBUTE *out;
    s32 i;
    int k;

    ctx->attributeNum = 0;
    ctx->attribute = NULL;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_ATTRIBUTE].ofs;
    out = (HSF_ATTRIBUTE *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_ATTRIBUTE) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_ATTRIBUTE) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FATTR_SIZE;
        u32 nameOfs = be32(rec + FATTR_NAME);
        s32 bitmapId;
        HSF_BITMAP *bmp;

        /* AttributeLoad's own -1 sentinel check (game/hsfload.c) -- unlike
         * Material/Object names, which resolve unconditionally. */
        out[i].name = (nameOfs != 0xFFFFFFFFu) ? GetStr(ctx, nameOfs) : NULL;

        out[i].animWorkP = NULL;  /* runtime-only; always 0 on disk for a fresh model (verified
                                    * against real title HSF bytes -- see mp6_hsf_native.h). */
        for (k = 0; k < 2; k++) out[i].unk_08[k] = rec[FATTR_UNK8 + k];
        out[i].colorCombineMode = rec[FATTR_UNK8 + 2];
        out[i].unkB = rec[FATTR_UNK8 + 3];
        out[i].kColor = bef32(rec + FATTR_KCOLOR);
        for (k = 0; k < 4; k++) out[i].unk_10[k] = rec[FATTR_UNK10 + k];
        out[i].nbtTpLvl = bef32(rec + FATTR_NBTTPLVL);
        for (k = 0; k < 8; k++) out[i].unk_18[k] = rec[FATTR_UNK18 + k];
        out[i].textureEnable = bef32(rec + FATTR_UNK20);
        for (k = 0; k < 4; k++) out[i].unk_24[k] = rec[FATTR_UNK24 + k];
        out[i].scale = ReadVec2f(rec + FATTR_SCALE);
        out[i].trans = ReadVec2f(rec + FATTR_TRANS);
        for (k = 0; k < 44; k++) out[i].unk_38[k] = rec[FATTR_UNK38 + k];
        out[i].wrapS = be32(rec + FATTR_WRAPS);
        out[i].wrapT = be32(rec + FATTR_WRAPT);
        for (k = 0; k < 12; k++) out[i].unk_6C[k] = rec[FATTR_UNK6C + k];
        out[i].maxLod = be32(rec + FATTR_MAXLOD);
        out[i].flag = be32(rec + FATTR_FLAG);

        bitmapId = (s32)be32(rec + FATTR_BITMAP);
        bmp = (bitmapId >= 0 && bitmapId < ctx->bitmapNum) ? &ctx->bitmap[bitmapId] : NULL;
        out[i].bitmap = bmp;
    }
    ctx->attribute = out;
    ctx->attributeNum = num;
}

/* ==========================================================================
 * Vertex arrays (HuVecF per element, real element-wise conversion --
 * matches VertexLoad's own HuCopyVecF call).
 * ========================================================================== */
static void LoadVertexArrays(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_VERTEX].num;
    const u8 *secBase;
    HSF_BUFFER *out;
    s32 i, j;

    ctx->vertexNum = 0;
    ctx->vertex = NULL;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_VERTEX].ofs;
    out = (HSF_BUFFER *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_BUFFER) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_BUFFER) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FBUF_SIZE;
        const u8 *poolBase = secBase + (u32)num * FBUF_SIZE;
        u32 nameOfs = be32(rec + FBUF_NAME);
        s32 count = (s32)be32(rec + FBUF_COUNT);
        u32 dataOfs = be32(rec + FBUF_DATA);
        HuVecF *data = NULL;

        out[i].name = GetStr(ctx, nameOfs);
        out[i].count = count;
        if (count > 0) {
            data = (HuVecF *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HuVecF) * (u32)count), ctx->mallocTag);
            for (j = 0; j < count; j++) {
                data[j] = ReadVecF(poolBase + dataOfs + (u32)j * 12);
            }
            /* Tell the GXSetArray bridge this buffer's real byte size --
             * see mp6_gxarray_registry.h. */
            mp6_gxarray_register(data, (uint32_t)(sizeof(HuVecF) * (u32)count));
        }
        out[i].data = data;
    }
    ctx->vertex = out;
    ctx->vertexNum = num;
}

/* ==========================================================================
 * Normal arrays. See this file's top-of-file note: element format (packed
 * HSF_S8VEC vs. float HuVecF) depends on whether the file has ANY cenv
 * (skinning) data. Read each model's normals at the stride that format
 * actually uses (float for a cenv model, packed bytes otherwise).
 * ========================================================================== */
static void LoadNormalArrays(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_NORMAL].num;
    const u8 *secBase;
    HSF_BUFFER *out;
    s32 i, j;
    u32 srcStride;

    ctx->normalNum = 0;
    ctx->normal = NULL;
    if (num <= 0) return;

    srcStride = ctx->normalIsFloat ? 12u : 3u;
    secBase = ctx->base + ctx->h.sec[FSEC_NORMAL].ofs;
    out = (HSF_BUFFER *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_BUFFER) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_BUFFER) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FBUF_SIZE;
        const u8 *poolBase = secBase + (u32)num * FBUF_SIZE;
        u32 nameOfs = be32(rec + FBUF_NAME);
        s32 count = (s32)be32(rec + FBUF_COUNT);
        u32 dataOfs = be32(rec + FBUF_DATA);
        void *data = NULL;

        out[i].name = GetStr(ctx, nameOfs);
        out[i].count = count;
        if (count > 0) {
            if (ctx->normalIsFloat) {
                /* A cenv (skinned) model's normals are stored as full float
                 * HuVecF on disk AND consumed as float -- game/hsfdraw.c
                 * submits GX_F32 when cenvNum != 0, and
                 * game/EnvelopeExec.c's SetEnvelop reads/writes them as
                 * Vec* (float). Keep them float here (no S8 quantization),
                 * exactly matching that consumption. */
                HuVecF *fdata = (HuVecF *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HuVecF) * (u32)count), ctx->mallocTag);
                for (j = 0; j < count; j++) {
                    fdata[j] = ReadVecF(poolBase + dataOfs + (u32)j * srcStride);
                }
                mp6_gxarray_register(fdata, (uint32_t)(sizeof(HuVecF) * (u32)count));
                data = fdata;
            } else {
                /* Non-cenv model: packed HSF_S8VEC (GX_S8), 3 signed bytes
                 * per normal -- see this file's own top-of-file note. */
                HSF_S8VEC *sdata = (HSF_S8VEC *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_S8VEC) * (u32)count), ctx->mallocTag);
                for (j = 0; j < count; j++) {
                    const u8 *src = poolBase + dataOfs + (u32)j * srcStride;
                    sdata[j].x = (s8)src[0];
                    sdata[j].y = (s8)src[1];
                    sdata[j].z = (s8)src[2];
                }
                mp6_gxarray_register(sdata, (uint32_t)(sizeof(HSF_S8VEC) * (u32)count));
                data = sdata;
            }
        }
        out[i].data = data;
    }
    ctx->normal = out;
    ctx->normalNum = num;
}

/* ==========================================================================
 * ST (texture coordinate) arrays -- HuVec2f, real conversion (matches
 * STLoad's own HuCopyVec2F call).
 * ========================================================================== */
static void LoadSTArrays(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_ST].num;
    const u8 *secBase;
    HSF_BUFFER *out;
    s32 i, j;

    ctx->stNum = 0;
    ctx->st = NULL;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_ST].ofs;
    out = (HSF_BUFFER *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_BUFFER) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_BUFFER) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FBUF_SIZE;
        const u8 *poolBase = secBase + (u32)num * FBUF_SIZE;
        u32 nameOfs = be32(rec + FBUF_NAME);
        s32 count = (s32)be32(rec + FBUF_COUNT);
        u32 dataOfs = be32(rec + FBUF_DATA);
        HuVec2f *data = NULL;

        out[i].name = GetStr(ctx, nameOfs);
        out[i].count = count;
        if (count > 0) {
            data = (HuVec2f *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HuVec2f) * (u32)count), ctx->mallocTag);
            for (j = 0; j < count; j++) {
                data[j] = ReadVec2f(poolBase + dataOfs + (u32)j * 8);
            }
            /* See LoadVertexArrays' own comment on mp6_gxarray_register. */
            mp6_gxarray_register(data, (uint32_t)(sizeof(HuVec2f) * (u32)count));
        }
        out[i].data = data;
    }
    ctx->st = out;
    ctx->stNum = num;
}

/* ==========================================================================
 * Color arrays -- raw GXColor-shaped bytes (4x u8: r,g,b,a), no swap
 * needed at all; matches ColorLoad's own (no-op passthrough) behavior.
 * ========================================================================== */
static void LoadColorArrays(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_COLOR].num;
    const u8 *secBase;
    HSF_BUFFER *out;
    s32 i;

    ctx->colorNum = 0;
    ctx->color = NULL;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_COLOR].ofs;
    out = (HSF_BUFFER *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_BUFFER) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_BUFFER) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FBUF_SIZE;
        const u8 *poolBase = secBase + (u32)num * FBUF_SIZE;
        u32 nameOfs = be32(rec + FBUF_NAME);
        s32 count = (s32)be32(rec + FBUF_COUNT);
        u32 dataOfs = be32(rec + FBUF_DATA);
        u8 *data = NULL;

        out[i].name = GetStr(ctx, nameOfs);
        out[i].count = count;
        if (count > 0) {
            data = (u8 *)HuMemDirectMallocNum(HEAP_MODEL, count * 4, ctx->mallocTag);
            memcpy(data, poolBase + dataOfs, (size_t)count * 4);
            /* See LoadVertexArrays' own comment on mp6_gxarray_register. */
            mp6_gxarray_register(data, (uint32_t)count * 4);
        }
        out[i].data = data;
    }
    ctx->color = out;
    ctx->colorNum = num;
}

/* ==========================================================================
 * Face groups. Each HSF_BUFFER-headed "group" owns `count` HSF_FACE
 * entries living in a POOL SHARED by every group in the section (computed
 * once, right after all the group headers); a TRISTRIP face's own strip
 * data lives in a further pool immediately after THAT group's own
 * `count` HSF_FACE entries -- matches game/hsfload.c's FaceLoad() exactly.
 * ========================================================================== */
static void LoadFaceGroups(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_FACE].num;
    const u8 *secBase;
    HSF_BUFFER *out;
    s32 i, j;

    ctx->faceNum = 0;
    ctx->face = NULL;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_FACE].ofs;
    out = (HSF_BUFFER *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_BUFFER) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_BUFFER) * (u32)num);

    /* The TRISTRIP pool is global to the face section: FaceLoad's strip pointer
         * ends at the last group's records and is never reset, so every group's strip
         * indices resolve from there, not per group. */
    {
        const u8 *poolBaseAll = secBase + (u32)num * FBUF_SIZE;
        const u8 *lastRec = secBase + (u32)(num - 1) * FBUF_SIZE;
        u32 lastDataOfs = be32(lastRec + FBUF_DATA);
        s32 lastCount = (s32)be32(lastRec + FBUF_COUNT);
        const u8 *stripPoolBase = poolBaseAll + lastDataOfs + (u32)lastCount * FFACE_SIZE;

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FBUF_SIZE;
        const u8 *poolBase = poolBaseAll;
        u32 nameOfs = be32(rec + FBUF_NAME);
        s32 count = (s32)be32(rec + FBUF_COUNT);
        u32 dataOfs = be32(rec + FBUF_DATA);
        const u8 *groupBase = poolBase + dataOfs;
        HSF_FACE *data = NULL;

        out[i].name = GetStr(ctx, nameOfs);
        out[i].count = count;

        if (count > 0) {
            data = (HSF_FACE *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_FACE) * (u32)count), ctx->mallocTag);
            memset(data, 0, sizeof(HSF_FACE) * (u32)count);

            for (j = 0; j < count; j++) {
                const u8 *frec = groupBase + (u32)j * FFACE_SIZE;
                u16 typeSrc = be16(frec + FFACE_TYPE);
                int k;

                data[j].typeSrc = typeSrc;
                data[j].mat = (s16)be16(frec + FFACE_MAT);
                for (k = 0; k < 3; k++) {
                    data[j].nbt[k] = bef32(frec + FFACE_NBT + (u32)k * 4);
                }

                if ((typeSrc & HSF_FACE_MASK) == HSF_FACE_TRISTRIP) {
                    s32 stripCount = (s32)be32(frec + FFACE_STRIP_COUNT);
                    u32 stripRawIdx = be32(frec + FFACE_STRIP_DATA);
                    HSF_FACE_INDEX *stripData = NULL;
                    int m;

                    for (m = 0; m < 3; m++) {
                        const u8 *idxp = frec + FFACE_STRIP_INDEX + (u32)m * FFACEIDX_SIZE;
                        data[j].strip.index[m].vertex = (s16)be16(idxp + 0);
                        data[j].strip.index[m].normal = (s16)be16(idxp + 2);
                        data[j].strip.index[m].color  = (s16)be16(idxp + 4);
                        data[j].strip.index[m].st     = (s16)be16(idxp + 6);
                    }
                    data[j].strip.count = (u32)stripCount;
                    if (stripCount > 0) {
                        const u8 *stripSrc = stripPoolBase + stripRawIdx * FFACEIDX_SIZE;
                        stripData = (HSF_FACE_INDEX *)HuMemDirectMallocNum(
                            HEAP_MODEL, (s32)(sizeof(HSF_FACE_INDEX) * (u32)stripCount), ctx->mallocTag);
                        for (m = 0; m < stripCount; m++) {
                            const u8 *idxp = stripSrc + (u32)m * FFACEIDX_SIZE;
                            stripData[m].vertex = (s16)be16(idxp + 0);
                            stripData[m].normal = (s16)be16(idxp + 2);
                            stripData[m].color  = (s16)be16(idxp + 4);
                            stripData[m].st     = (s16)be16(idxp + 6);
                        }
                    }
                    data[j].strip.data = stripData;
                } else {
                    int m;
                    for (m = 0; m < 4; m++) {
                        const u8 *idxp = frec + FFACE_INDEX4 + (u32)m * FFACEIDX_SIZE;
                        data[j].index[m].vertex = (s16)be16(idxp + 0);
                        data[j].index[m].normal = (s16)be16(idxp + 2);
                        data[j].index[m].color  = (s16)be16(idxp + 4);
                        data[j].index[m].st     = (s16)be16(idxp + 6);
                    }
                }
            }
        }
        out[i].data = data;
        /* Parse-time face-index validation: logs the same out-of-range
         * vertex-index sweep the DL-build-time check runs (hsfdraw.c.patch),
         * but against the just-decoded source bytes here -- a bad-here/
         * good-there diff separates "source blob or parse offsets wrong"
         * from "heap stomp between parse and DL build". Env-gated by
         * MP6_DL_DUMP (see docs/DEBUGGING.md); no output otherwise. */
        if (MP6_DL_DUMP_ON() && count > 0 && data != NULL) {
            s32 badV = 0, vRef = -1;
            s32 fj;
            int kk;
            for (fj = 0; fj < count; fj++) {
                HSF_FACE *f = &data[fj];
                s32 nIdx = ((f->typeSrc & 0x7) == 3) ? 4 : ((f->typeSrc & 0x7) == 2) ? 3 : 0;
                for (kk = 0; kk < nIdx; kk++) {
                    if (f->index[kk].vertex > vRef) vRef = f->index[kk].vertex;
                    if (f->index[kk].vertex < 0) badV++;
                }
                if ((f->typeSrc & 0x7) == 4) {
                    u32 m2;
                    for (m2 = 0; f->strip.data && m2 < f->strip.count; m2++) {
                        if (f->strip.data[m2].vertex > vRef) vRef = f->strip.data[m2].vertex;
                        if (f->strip.data[m2].vertex < 0) badV++;
                    }
                }
            }
            printf("[FACE-PARSE] group=%s count=%d maxVtxIdx=%d negV=%d\n",
                   out[i].name ? out[i].name : "(null)", count, (int)vRef, (int)badV);
            fflush(stdout);
        }
    }
    } /* close the section-global stripPoolBase scope */
    ctx->face = out;
    ctx->faceNum = num;
}

/* Face-corner sanitization. The preflight proves every face record is inside
 * the file, but one shipped mesh (the Boo shopkeeper's 2-vertex "itemhook_R"
 * marker, in all three copies of the model) names vertex 2. Retail just
 * overreads; rejecting the model hid the character, so the preflight counts
 * such corners and this clamps them, making the primitive degenerate and
 * invisible. Only corners the validator ranges over are touched (TRI 0..2,
 * TRISTRIP 0..2 plus its pool, others 0..3). Color/ST clamp toward their -1
 * "unused" sentinel. */
static s16 ClampFaceCornerIdx(s16 v, s32 count, s16 lo, LoadCtx *ctx)
{
    s16 hi = (count > 0) ? (s16)(count - 1) : lo;
    if (v >= lo && v <= hi) return v;
    (void)ctx;
    return v < lo ? lo : hi;
}

static void SanitizeFaceIndexSet(HSF_FACE_INDEX *idx, s32 vc, s32 nc,
                                 s32 cc, s32 sc, LoadCtx *ctx)
{
    idx->vertex = ClampFaceCornerIdx(idx->vertex, vc, 0, ctx);
    idx->normal = ClampFaceCornerIdx(idx->normal, nc, 0, ctx);
    idx->color  = ClampFaceCornerIdx(idx->color,  cc, -1, ctx);
    idx->st     = ClampFaceCornerIdx(idx->st,     sc, -1, ctx);
}

static void SanitizeMeshFaceCorners(LoadCtx *ctx, HSF_OBJECT *obj)
{
    HSF_BUFFER *group = obj->mesh.face;
    s32 vc = (obj->mesh.vertex != NULL) ? obj->mesh.vertex->count : 0;
    s32 nc = (obj->mesh.normal != NULL) ? obj->mesh.normal->count : 0;
    s32 sc = (obj->mesh.st != NULL) ? obj->mesh.st->count : 0;
    s32 cc = (obj->mesh.color != NULL) ? obj->mesh.color->count : 0;
    s32 j;
    int k;

    /* Preflight guarantees any accepted mesh with face corners has
     * non-empty vertex+normal buffers; a mesh without them has nothing
     * drawable to sanitize. */
    if (group == NULL || group->data == NULL || vc <= 0 || nc <= 0) return;

    for (j = 0; j < group->count; j++) {
        HSF_FACE *f = &((HSF_FACE *)group->data)[j];
        if ((f->typeSrc & HSF_FACE_MASK) == HSF_FACE_TRISTRIP) {
            u32 m;
            for (k = 0; k < 3; k++) {
                SanitizeFaceIndexSet(&f->strip.index[k], vc, nc, cc, sc, ctx);
            }
            for (m = 0; f->strip.data != NULL && m < f->strip.count; m++) {
                SanitizeFaceIndexSet(&f->strip.data[m], vc, nc, cc, sc, ctx);
            }
        } else {
            int corners = ((f->typeSrc & HSF_FACE_MASK) == HSF_FACE_TRI) ? 3 : 4;
            for (k = 0; k < corners; k++) {
                SanitizeFaceIndexSet(&f->index[k], vc, nc, cc, sc, ctx);
            }
        }
    }
}

/* Per-mesh SHAPE (morph) binding, HSF_MESH.shapeNum/.shape. This drives w01's
 * launcher flower petals; with the fields left 0 the morph silently never ran.
 *
 * `shape` is a symbol-pool index whose shapeNum entries are vertex-buffer
 * indices (like mesh.child), not shape-section indices.
 *
 * SetShapeMain needs: every pose non-NULL (so binding is all-or-nothing; a
 * failure keeps the static pose), no pose longer than the live buffer, and
 * non-decreasing pose counts (the next pose is read under the current count).
 * MESH_SHAPE_MAX (33, the morphWeight size) applies only to shapeType 2, the
 * only branch that reads morphWeight: m609's poly meshes have shapeNum 61.
 * Poses are separate buffers from the live one, so the morph recomputes from
 * untouched data each frame; with cenv as well, ShapeProc's writeNum makes
 * skinning read the morphed buffer, as on retail.
 *
 * Over every shipped HSF (9,649 models): 225 shape meshes, all bound, none
 * refused, no shapeType 2, no pose aliasing its live buffer. A refusal at
 * runtime means content this loader has never seen. */

/* SetShapeMain's shapeType==2 branch indexes mesh.morphWeight[i] for
 * i < shapeNum; that array is 33 floats wide (game/hsfformat.h).  No OTHER
 * shapeType touches morphWeight, so this is not a general shapeNum cap --
 * see the header comment's fourth bullet. */
#define MESH_SHAPE_WEIGHTED_MAX 33
#define MESH_SHAPETYPE_WEIGHTED 2

static void BindMeshShape(LoadCtx *ctx, HSF_OBJECT *obj, const u8 *mrec)
{
    u32 num = be32(mrec + FMESH_SHAPENUM);
    u32 sym = be32(mrec + FMESH_SHAPE);
    u8 shapeType = mrec[FMESH_SHAPETYPE];
    HSF_BUFFER **arr;
    s32 liveCount;
    s32 prevCount;
    u32 j;

    obj->mesh.shapeNum = 0;
    obj->mesh.shape = NULL;
    if (num == 0) return;

    /* Refusals below are counted, not fatal: an unbound mesh draws its static
     * pose, which is strictly the pre-existing behaviour of this loader. */
    if ((shapeType == MESH_SHAPETYPE_WEIGHTED && num > MESH_SHAPE_WEIGHTED_MAX)
            || !SymSliceInPool(ctx, sym, num)
            || obj->mesh.vertex == NULL || obj->mesh.vertex->data == NULL
            || obj->mesh.vertex->count <= 0) {
        return;
    }
    liveCount = obj->mesh.vertex->count;
    prevCount = 0;
    for (j = 0; j < num; j++) {
        u32 vtxIdx = SymAt(ctx, sym + j);
        const HSF_BUFFER *pose;
        if (vtxIdx >= (u32)ctx->vertexNum) {
            return;
        }
        pose = &ctx->vertex[vtxIdx];
        /* pose->count > liveCount would overrun the WRITE target; a count
         * below its predecessor's would overrun the next-pose READ (see the
         * header comment's second and third bullets). */
        if (pose->data == NULL || pose->count <= 0
                || pose->count > liveCount || pose->count < prevCount) {
            return;
        }
        prevCount = pose->count;
    }

    /* Every pose resolved -- allocate only now, so a refusal costs no heap. */
    arr = (HSF_BUFFER **)HuMemDirectMallocNum(
        HEAP_MODEL, (s32)(sizeof(HSF_BUFFER *) * num), ctx->mallocTag);
    for (j = 0; j < num; j++) {
        arr[j] = &ctx->vertex[SymAt(ctx, sym + j)];
    }
    obj->mesh.shape = arr;
    obj->mesh.shapeNum = num;
}

/* Objects in two passes: (1) every object's fields, sub-struct and child list
 * over the whole array (not just reachable ones); (2) parent pointers, each
 * container stamping its children (no recursion). */
static void LoadObjects(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_OBJECT].num;
    const u8 *secBase;
    HSF_OBJECT *out;
    s32 i, j;
    s32 rootIdx = -1;

    ctx->objectNum = 0;
    ctx->object = NULL;
    ctx->root = NULL;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_OBJECT].ofs;
    out = (HSF_OBJECT *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_OBJECT) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_OBJECT) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FOBJ_SIZE;
        const u8 *mrec = rec + FOBJ_MESH_BASE;
        u32 nameOfs = be32(rec + FOBJ_NAME);
        u32 type = be32(rec + FOBJ_TYPE);
        s32 rawParent = (s32)be32(mrec + FMESH_PARENT);

        out[i].name = GetStr(ctx, nameOfs);
        out[i].type = type;
        out[i].constData = NULL;  /* populated later, by MakeDisplayList -- see mp6_hsf_native.h */
        out[i].flags = be32(rec + FOBJ_FLAGS);

        if (rawParent == -1 && rootIdx == -1) {
            /* First (only, in every well-formed file) parent==-1 sentinel --
             * matches the original's own linear scan in ObjectLoad(). */
            rootIdx = i;
        }

        if (type == HSF_OBJ_CAMERA) {
            out[i].camera.pos = ReadVecF(mrec + FCAM_POS);
            out[i].camera.target = ReadVecF(mrec + FCAM_TARGET);
            out[i].camera.upRot = bef32(mrec + FCAM_UPROT);
            out[i].camera.fov = bef32(mrec + FCAM_FOV);
            out[i].camera.near = bef32(mrec + FCAM_NEAR);
            out[i].camera.far = bef32(mrec + FCAM_FAR);
            continue;
        }
        if (type == HSF_OBJ_LIGHT) {
            out[i].light.pos = ReadVecF(mrec + FLIGHT_POS);
            out[i].light.target = ReadVecF(mrec + FLIGHT_TARGET);
            out[i].light.type = mrec[FLIGHT_TYPE];
            out[i].light.r = mrec[FLIGHT_R];
            out[i].light.g = mrec[FLIGHT_G];
            out[i].light.b = mrec[FLIGHT_B];
            out[i].light.unk2C = bef32(mrec + FLIGHT_UNK2C);
            out[i].light.refDistance = bef32(mrec + FLIGHT_REFDIST);
            out[i].light.refBrightness = bef32(mrec + FLIGHT_REFBRIGHT);
            out[i].light.cutoff = bef32(mrec + FLIGHT_CUTOFF);
            continue;
        }

        /* MESH, NULL1, REPLICA, ROOT, JOINT, NULL2, NULL3, MAP -- all share
         * HSF_MESH's layout. Every one of them has parent/childNum/child +
         * base/curr transforms; only MESH populates min/max/morph and the
         * vertex/normal/st/color/face/material/attribute links, and only
         * REPLICA populates the union's alternate `replica` slot. */
        {
            u32 childNum = be32(mrec + FMESH_CHILDNUM);
            u32 childPoolIdx = be32(mrec + FMESH_CHILD);
            HSF_OBJECT **childArr = NULL;

            out[i].mesh.childNum = childNum;
            out[i].mesh.base = ReadTransform(mrec + FMESH_BASE_XFORM);
            /* curr: the file's own value, as the GameCube loader leaves it
             * in place. A model with a motion draws from curr
             * (attachMotionF in game/hsfdraw.c), and a hidden one is not
             * evaluated until it is shown, so its first visible frame uses
             * this. A copy of base drew Body Builder's intro sparks full
             * size for one frame before their fade-in. */
            out[i].mesh.curr = ReadTransform(mrec + FMESH_CURR_XFORM);

            if (childNum > 0) {
                childArr = (HSF_OBJECT **)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_OBJECT *) * childNum), ctx->mallocTag);
                for (j = 0; j < (s32)childNum; j++) {
                    u32 childObjIdx = SymAt(ctx, childPoolIdx + (u32)j);
                    childArr[j] = (childObjIdx < (u32)num) ? &out[childObjIdx] : NULL;
                }
            }
            out[i].mesh.child = childArr;

            if (type == HSF_OBJ_REPLICA) {
                u32 replicaIdx = be32(mrec + FMESH_REPLICA);
                out[i].mesh.replica = (replicaIdx < (u32)num) ? &out[replicaIdx] : NULL;
            } else if (type == HSF_OBJ_MESH) {
                s32 vertexId, normalId, stId, colorId, faceId, attrFlag;

                out[i].mesh.mesh.min = ReadVecF(mrec + FMESH_MESH_MIN);
                out[i].mesh.mesh.max = ReadVecF(mrec + FMESH_MESH_MAX);
                out[i].mesh.mesh.baseMorph = bef32(mrec + FMESH_MESH_BASEMORPH);
                for (j = 0; j < 33; j++) {
                    out[i].mesh.mesh.morphWeight[j] = bef32(mrec + FMESH_MESH_MORPHWEIGHT + (u32)j * 4);
                }

                vertexId = (s32)be32(mrec + FMESH_VERTEX);
                normalId = (s32)be32(mrec + FMESH_NORMAL);
                stId = (s32)be32(mrec + FMESH_ST);
                colorId = (s32)be32(mrec + FMESH_COLOR);
                faceId = (s32)be32(mrec + FMESH_FACE);
                attrFlag = (s32)be32(mrec + FMESH_ATTRIBUTE);

                out[i].mesh.vertex = (vertexId >= 0 && vertexId < ctx->vertexNum) ? &ctx->vertex[vertexId] : NULL;
                out[i].mesh.normal = (normalId >= 0 && normalId < ctx->normalNum) ? &ctx->normal[normalId] : NULL;
                out[i].mesh.st     = (stId >= 0 && stId < ctx->stNum) ? &ctx->st[stId] : NULL;
                out[i].mesh.color  = (colorId >= 0 && colorId < ctx->colorNum) ? &ctx->color[colorId] : NULL;
                out[i].mesh.face   = (faceId >= 0 && faceId < ctx->faceNum) ? &ctx->face[faceId] : NULL;
                /* Whole-array pointers, not per-object indices -- matches the
                 * original's own unconditional `newObj->mesh.material =
                 * Model.material;` (per-face indexing happens via
                 * HSF_FACE.mat instead) and `(s32)data->attribute >= 0` sign
                 * check for whether this mesh uses attributes/textures at
                 * all. */
                out[i].mesh.material = ctx->material;
                out[i].mesh.attribute = (attrFlag >= 0) ? ctx->attribute : NULL;

                out[i].mesh.writeNum = mrec[FMESH_WRITENUM];
                out[i].mesh.unk121 = mrec[FMESH_UNK121];
                out[i].mesh.shapeType = mrec[FMESH_SHAPETYPE];
                out[i].mesh.matPass = mrec[FMESH_MATPASS];

                /* Clamp any out-of-range face corner VALUES against this
                 * mesh's just-bound buffers -- see the function's own
                 * header comment (retail Boo shopkeeper authoring defect;
                 * preflight counts, this pass repairs). */
                SanitizeMeshFaceCorners(ctx, &out[i]);

                /* The cluster per-mesh fields stay 0/NULL: the cluster deform
                 * path (game/ClusterExec.c) works off the hsf-level cluster
                 * array + cluster->target, NOT obj->mesh.cluster (confirmed
                 * by direct source review). */
                out[i].mesh.clusterNum = 0;
                out[i].mesh.cluster = NULL;

                /* Shape is the opposite case -- game/ShapeExec.c's ShapeProc
                 * gates the whole vertex morph on obj->mesh.shapeNum, so this
                 * binding IS the morph. See BindMeshShape's header comment
                 * (and note it needs mesh.vertex, bound just above). */
                BindMeshShape(ctx, &out[i], mrec);

                /* Skinning: EnvelopeExec reads vtxtop/normtop as the bind pose and writes the
                                 * live vertex/normal buffers, so they are separate copies made once here.
                                 * NULL in models without cenv. */
                if (ctx->cenvNum > 0) {
                    u32 meshCenvNum = be32(mrec + FMESH_CENVNUM);
                    s32 meshCenvIdx = (s32)be32(mrec + FMESH_CENV);
                    out[i].mesh.cenvNum = meshCenvNum;
                    out[i].mesh.cenv = FindCenvById(ctx, meshCenvIdx);
                    if (meshCenvNum > 0 && out[i].mesh.vertex && out[i].mesh.vertex->data &&
                        out[i].mesh.normal && out[i].mesh.normal->data) {
                        s32 vcount = out[i].mesh.vertex->count;
                        s32 ncount = out[i].mesh.normal->count;
                        HuVecF *vt = (HuVecF *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HuVecF) * (u32)vcount), ctx->mallocTag);
                        HuVecF *nt = (HuVecF *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HuVecF) * (u32)ncount), ctx->mallocTag);
                        /* normal->data is float HuVecF here because
                         * ctx->normalIsFloat is set whenever the model has
                         * cenv -- see LoadNormalArrays. */
                        memcpy(vt, out[i].mesh.vertex->data, sizeof(HuVecF) * (u32)vcount);
                        memcpy(nt, out[i].mesh.normal->data, sizeof(HuVecF) * (u32)ncount);
                        out[i].mesh.vtxtop = vt;
                        out[i].mesh.normtop = nt;
                    } else {
                        out[i].mesh.vtxtop = NULL;
                        out[i].mesh.normtop = NULL;
                    }
                } else {
                    out[i].mesh.cenvNum = 0;
                    out[i].mesh.cenv = NULL;
                    out[i].mesh.vtxtop = NULL;
                    out[i].mesh.normtop = NULL;
                }
            }
            /* NULL1/ROOT/JOINT/NULL2/NULL3/MAP: nothing further to do --
             * parent/childNum/child/base/curr (already set above) are
             * everything game/hsfdraw.c's objNull/objRoot/objJoint/objMap
             * read for these types. */
        }
    }

    /* Pass 2: parent pointers (see this function's own header comment). */
    for (i = 0; i < num; i++) {
        u32 type = out[i].type;
        if (type == HSF_OBJ_CAMERA || type == HSF_OBJ_LIGHT) continue;
        for (j = 0; j < (s32)out[i].mesh.childNum; j++) {
            HSF_OBJECT *child = out[i].mesh.child ? out[i].mesh.child[j] : NULL;
            if (child) child->mesh.parent = &out[i];
        }
    }

    if (rootIdx < 0) {
        MP6_LOG_ONCE("HSF", "LoadObjects-no-root-found");
        rootIdx = 0;  /* defensive fallback for a malformed file; see mp6_hsf_native.h */
    }

    ctx->object = out;
    ctx->objectNum = num;
    ctx->root = &out[rootIdx];
}

/* ==========================================================================
 * CLUSTER (vertex morphs: the opening storybook's page curl) with its PART
 * section, and SHAPE. Consumed unmodified by ClusterExec.c and
 * Hu3DMotionClusterSet (called by Hu3DModelCreate when clusterNum != 0). The
 * morph writes the model's vertex buffer in place each frame and Aurora reads
 * it live, so nothing is allocated per frame.
 * ========================================================================== */

/* game/hsfload.c's PartLoad(): each part's `vertex` is a u16-ELEMENT index
 * into the shared part-vertex pool (right after all the part headers); each
 * part then owns `num` consecutive u16 vertex indices there. */
static void LoadParts(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_PART].num;
    const u8 *secBase;
    const u8 *poolBase;
    HSF_PART *out;
    s32 i, j;

    ctx->part = NULL;
    ctx->partNum = 0;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_PART].ofs;
    poolBase = secBase + (u32)num * FPART_SIZE;  /* u16 pool, right after all part headers */
    out = (HSF_PART *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_PART) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_PART) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FPART_SIZE;
        u32 partNum = be32(rec + FPART_NUM);
        u32 vtxElemOfs = be32(rec + FPART_VERTEX);  /* a u16-ELEMENT index, so *2 for the byte offset */
        u16 *vtx = NULL;

        out[i].name = GetStr(ctx, be32(rec + FPART_NAME));
        out[i].num = partNum;
        if (partNum > 0) {
            vtx = (u16 *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(u16) * partNum), ctx->mallocTag);
            for (j = 0; j < (s32)partNum; j++) {
                vtx[j] = be16(poolBase + (vtxElemOfs + (u32)j) * 2);
            }
        }
        out[i].vertex = vtx;
    }
    ctx->part = out;
    ctx->partNum = num;
}

static HSF_PART *FindPartById(const LoadCtx *ctx, s32 id)
{
    /* game/hsfload.c's SearchPartPtr(): -1 == none. */
    if (id < 0 || id >= ctx->partNum) return NULL;
    return &ctx->part[id];
}

/* hsfload.c's ClusterLoad: targetName is stored as the string, because
 * ClusterAdjustObject replaces it with the object index once (guarded by
 * `adjusted`, which must start 0); vertex is a symbol-pool index like
 * mesh.child. */
static void LoadClusters(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_CLUSTER].num;
    const u8 *secBase;
    HSF_CLUSTER *out;
    s32 i, j, k;

    ctx->cluster = NULL;
    ctx->clusterNum = 0;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_CLUSTER].ofs;
    out = (HSF_CLUSTER *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_CLUSTER) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_CLUSTER) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FCLU_SIZE;
        s32 partId = (s32)be32(rec + FCLU_PART);
        u32 vertexNum = be32(rec + FCLU_VERTEXNUM);
        u32 vertexSym = be32(rec + FCLU_VERTEX);
        HSF_BUFFER **vtxArr = NULL;

        out[i].name[0] = GetStr(ctx, be32(rec + FCLU_NAME0));
        out[i].name[1] = GetStr(ctx, be32(rec + FCLU_NAME1));
        out[i].targetName = GetStr(ctx, be32(rec + FCLU_TARGETNAME));  /* ClusterAdjustObject overwrites -> index */
        out[i].part = FindPartById(ctx, partId);
        out[i].index = bef32(rec + FCLU_INDEX);
        for (k = 0; k < 32; k++) {
            out[i].weight[k] = bef32(rec + FCLU_WEIGHT + (u32)k * 4);
        }
        out[i].adjusted = 0;  /* MUST be 0 -- see this function's own header comment */
        out[i].unk95 = rec[FCLU_UNK95];
        out[i].type = be16(rec + FCLU_TYPE);
        out[i].vertexNum = vertexNum;

        if (vertexNum > 0) {
            vtxArr = (HSF_BUFFER **)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_BUFFER *) * vertexNum), ctx->mallocTag);
            for (j = 0; j < (s32)vertexNum; j++) {
                u32 vtxIdx = SymAt(ctx, vertexSym + (u32)j);
                vtxArr[j] = (vtxIdx < (u32)ctx->vertexNum) ? &ctx->vertex[vtxIdx] : NULL;
            }
        }
        out[i].vertex = vtxArr;
    }
    ctx->cluster = out;
    ctx->clusterNum = num;
}

/* game/hsfload.c's FindClusterName(): linear search on name[0]. Motion
 * CLUSTER/CLUSTER_WEIGHT tracks resolve their target string to a cluster
 * index this way (see LoadMotion). */
static s32 FindClusterIdxByName(const LoadCtx *ctx, const char *name)
{
    s32 i;
    for (i = 0; i < ctx->clusterNum; i++) {
        if (ctx->cluster[i].name[0] && strcmp(ctx->cluster[i].name[0], name) == 0) return i;
    }
    return -1;
}

/* game/hsfload.c's ShapeLoad(): num16[1] is the vertex-buffer count; `vertex`
 * is a symbol-pool index whose entries are vertex-buffer indices. */
static void LoadShapes(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_SHAPE].num;
    const u8 *secBase;
    HSF_SHAPE *out;
    s32 i, j;

    ctx->shape = NULL;
    ctx->shapeNum = 0;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_SHAPE].ofs;
    out = (HSF_SHAPE *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_SHAPE) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_SHAPE) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FSHP_SIZE;
        u16 count = be16(rec + FSHP_NUM16 + 2);  /* num16[1] */
        u32 vertexSym = be32(rec + FSHP_VERTEX);
        HSF_BUFFER **vtxArr = NULL;

        out[i].name = GetStr(ctx, be32(rec + FSHP_NAME));
        out[i].num16[0] = be16(rec + FSHP_NUM16 + 0);
        out[i].num16[1] = count;

        if (count > 0) {
            vtxArr = (HSF_BUFFER **)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_BUFFER *) * (u32)count), ctx->mallocTag);
            for (j = 0; j < count; j++) {
                u32 vtxIdx = SymAt(ctx, vertexSym + (u32)j);
                vtxArr[j] = (vtxIdx < (u32)ctx->vertexNum) ? &ctx->vertex[vtxIdx] : NULL;
            }
        }
        out[i].vertex = vtxArr;
    }
    ctx->shape = out;
    ctx->shapeNum = num;
}

/* ==========================================================================
 * CENV (envelope skinning) with SKELETON (bind pose) and MATRIX (bone
 * palette): the opening storybook's chain and other skinned meshes.
 * EnvelopeExec deforms the vertex and normal buffers in place from a bind-pose
 * copy. hsfdraw switches normals to float when cenvNum != 0, so cenv models
 * load float normals (ctx->normalIsFloat). Everything allocates once.
 * ========================================================================== */

/* game/hsfload.c's CenvLoad(): a two-region pool -- the single/dual/multi
 * arrays sit right after all the cenv headers (dataP); the dual/multi WEIGHT
 * sub-arrays sit right after ALL of those (weightP). Every header field that
 * points into either pool is a byte offset relative to that pool's base,
 * exactly as the original's in-place `+dataP`/`+weightP` arithmetic uses. */
static void LoadCenv(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_CENV].num;
    const u8 *secBase, *dataP, *weightP;
    HSF_CENV *out;
    s32 i, j, k;
    u32 weightCursor;

    ctx->cenv = NULL;
    ctx->cenvNum = 0;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_CENV].ofs;
    dataP = secBase + (u32)num * FCENV_SIZE;
    out = (HSF_CENV *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_CENV) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_CENV) * (u32)num);

    /* Pass 1: sum the single/dual/multi array sizes across ALL cenvs to
     * locate weightP, exactly as CenvLoad's own first loop does. */
    weightCursor = 0;
    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FCENV_SIZE;
        weightCursor += be32(rec + FCENV_SINGLECOUNT) * FCSINGLE_SIZE;
        weightCursor += be32(rec + FCENV_DUALCOUNT) * FCDUAL_SIZE;
        weightCursor += be32(rec + FCENV_MULTICOUNT) * FCMULTI_SIZE;
    }
    weightP = dataP + weightCursor;

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FCENV_SIZE;
        u32 singleOfs = be32(rec + FCENV_SINGLEDATA);
        u32 dualOfs = be32(rec + FCENV_DUALDATA);
        u32 multiOfs = be32(rec + FCENV_MULTIDATA);
        u32 sc = be32(rec + FCENV_SINGLECOUNT);
        u32 dc = be32(rec + FCENV_DUALCOUNT);
        u32 mc = be32(rec + FCENV_MULTICOUNT);

        out[i].name = GetStr(ctx, be32(rec + FCENV_NAME));
        out[i].singleCount = sc;
        out[i].dualCount = dc;
        out[i].multiCount = mc;
        out[i].vtxCount = be32(rec + FCENV_VTXCOUNT);
        out[i].copyCount = be32(rec + FCENV_COPYCOUNT);

        if (sc > 0) {
            HSF_CENV_SINGLE *s = (HSF_CENV_SINGLE *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_CENV_SINGLE) * sc), ctx->mallocTag);
            const u8 *sp = dataP + singleOfs;
            for (j = 0; j < (s32)sc; j++) {
                const u8 *r = sp + (u32)j * FCSINGLE_SIZE;
                s[j].target = be32(r + FCSINGLE_TARGET);
                s[j].pos = be16(r + FCSINGLE_POS);
                s[j].posNum = be16(r + FCSINGLE_POSNUM);
                s[j].normal = be16(r + FCSINGLE_NORMAL);
                s[j].normalNum = be16(r + FCSINGLE_NORMALNUM);
            }
            out[i].singleData = s;
        }
        if (dc > 0) {
            HSF_CENV_DUAL *d = (HSF_CENV_DUAL *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_CENV_DUAL) * dc), ctx->mallocTag);
            const u8 *dp = dataP + dualOfs;
            memset(d, 0, sizeof(HSF_CENV_DUAL) * dc);
            for (j = 0; j < (s32)dc; j++) {
                const u8 *r = dp + (u32)j * FCDUAL_SIZE;
                u32 wn = be32(r + FCDUAL_WEIGHTNUM);
                u32 wOfs = be32(r + FCDUAL_WEIGHT);
                d[j].target1 = be32(r + FCDUAL_TARGET1);
                d[j].target2 = be32(r + FCDUAL_TARGET2);
                d[j].weightNum = wn;
                if (wn > 0) {
                    HSF_CENV_DUAL_WEIGHT *w = (HSF_CENV_DUAL_WEIGHT *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_CENV_DUAL_WEIGHT) * wn), ctx->mallocTag);
                    const u8 *wp = weightP + wOfs;
                    for (k = 0; k < (s32)wn; k++) {
                        const u8 *wr = wp + (u32)k * FCDW_SIZE;
                        w[k].weight = bef32(wr + FCDW_WEIGHT);
                        w[k].pos = be16(wr + FCDW_POS);
                        w[k].posNum = be16(wr + FCDW_POSNUM);
                        w[k].normal = be16(wr + FCDW_NORMAL);
                        w[k].normalNum = be16(wr + FCDW_NORMALNUM);
                    }
                    d[j].weight = w;
                }
            }
            out[i].dualData = d;
        }
        if (mc > 0) {
            HSF_CENV_MULTI *m = (HSF_CENV_MULTI *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_CENV_MULTI) * mc), ctx->mallocTag);
            const u8 *mp = dataP + multiOfs;
            memset(m, 0, sizeof(HSF_CENV_MULTI) * mc);
            for (j = 0; j < (s32)mc; j++) {
                const u8 *r = mp + (u32)j * FCMULTI_SIZE;
                u32 wn = be32(r + FCMULTI_WEIGHTNUM);
                u32 wOfs = be32(r + FCMULTI_WEIGHT);
                m[j].weightNum = wn;
                m[j].pos = be16(r + FCMULTI_POS);
                m[j].posNum = be16(r + FCMULTI_POSNUM);
                m[j].normal = be16(r + FCMULTI_NORMAL);
                m[j].normalNum = be16(r + FCMULTI_NORMALNUM);
                if (wn > 0) {
                    HSF_CENV_MULTI_WEIGHT *w = (HSF_CENV_MULTI_WEIGHT *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_CENV_MULTI_WEIGHT) * wn), ctx->mallocTag);
                    const u8 *wp = weightP + wOfs;
                    for (k = 0; k < (s32)wn; k++) {
                        const u8 *wr = wp + (u32)k * FCMW_SIZE;
                        w[k].target = be32(wr + FCMW_TARGET);
                        w[k].value = bef32(wr + FCMW_VALUE);
                    }
                    m[j].weight = w;
                }
            }
            out[i].multiData = m;
        }
    }
    ctx->cenv = out;
    ctx->cenvNum = num;
}

static HSF_CENV *FindCenvById(const LoadCtx *ctx, s32 id)
{
    /* game/hsfload.c's SearchCenvPtr(): -1 == none. */
    if (id < 0 || id >= ctx->cenvNum) return NULL;
    return &ctx->cenv[id];
}

/* game/hsfload.c's SkeletonLoad(): name(string ofs) + a plain HSF_TRANSFORM. */
static void LoadSkeleton(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_SKELETON].num;
    const u8 *secBase;
    HSF_SKELETON *out;
    s32 i;

    ctx->skeleton = NULL;
    ctx->skeletonNum = 0;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_SKELETON].ofs;
    out = (HSF_SKELETON *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_SKELETON) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_SKELETON) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FSKEL_SIZE;
        out[i].name = GetStr(ctx, be32(rec + FSKEL_NAME));
        out[i].transform = ReadTransform(rec + FSKEL_TRANSFORM);
    }
    ctx->skeleton = out;
    ctx->skeletonNum = num;
}

/* MatrixLoad: InitEnvelope fills the bone palette itself, so this only
 * allocates a zeroed palette, sized with slack over base_idx + count +
 * count * meshCount + count. */
static void LoadMatrix(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_MATRIX].num;
    const u8 *rec;
    u32 baseIdx, count, meshCount, paletteLen;
    uint64_t paletteNeed;
    HSF_MATRIX *out;
    Mtx *mtxData;
    s32 i;

    ctx->matrix = NULL;
    ctx->matrixNum = 0;
    if (num <= 0) return;

    rec = ctx->base + ctx->h.sec[FSEC_MATRIX].ofs;
    baseIdx = be32(rec + FMTX_BASEIDX);
    count = be32(rec + FMTX_COUNT);

    /* meshCount = number of HSF_OBJ_MESH objects -- the SetRevMtx/SetEnvelop
     * palette stride multiplier (see this function's own header comment). */
    meshCount = 0;
    for (i = 0; i < ctx->objectNum; i++) {
        if (ctx->object[i].type == HSF_OBJ_MESH) meshCount++;
    }
    /* Exact highest consumer families, plus slack: SetMtx indexes
     * baseIdx+object, SetRevMtx indexes baseIdx+count*mesh+object, and
     * SetEnvelop indexes baseIdx+count*(mesh+1).  Preflight has already
     * proved the resulting byte allocation fits signed s32. */
    paletteNeed = meshCount;
#define MP6_HSF_MATRIX_NEED(expr) do { uint64_t need = (expr); \
        if (need > paletteNeed) paletteNeed = need; } while (0)
    MP6_HSF_MATRIX_NEED((uint64_t)baseIdx + (uint32_t)ctx->objectNum);
    MP6_HSF_MATRIX_NEED((uint64_t)baseIdx + (uint64_t)count * meshCount
                        + (uint32_t)ctx->objectNum);
    MP6_HSF_MATRIX_NEED((uint64_t)baseIdx + (uint64_t)count * (meshCount + 1u));
#undef MP6_HSF_MATRIX_NEED
    paletteLen = (u32)(paletteNeed + 64u);
    if (MP6_HSF_VERBOSE_ON())
        printf("[HSF] matrix palette: base=%u count=%u meshes=%u objects=%d -> %u matrices (%u KB)\n",
               (unsigned)baseIdx, (unsigned)count, (unsigned)meshCount, (int)ctx->objectNum,
               (unsigned)paletteLen, (unsigned)((sizeof(Mtx) * paletteLen) >> 10));

    out = (HSF_MATRIX *)HuMemDirectMallocNum(HEAP_MODEL, (s32)sizeof(HSF_MATRIX), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_MATRIX));
    mtxData = (Mtx *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(Mtx) * paletteLen), ctx->mallocTag);
    memset(mtxData, 0, sizeof(Mtx) * paletteLen);
    out->base_idx = baseIdx;
    out->count = count;
    out->data = mtxData;

    ctx->matrix = out;
    ctx->matrixNum = num;
}

/* MAPATTR, as hsfload.c's MapAttrLoad (see FMAPATTR_* above). */
static void LoadMapAttr(LoadCtx *ctx)
{
    s32 num = ctx->h.sec[FSEC_MAPATTR].num;
    const u8 *secBase;
    const u8 *poolBase;
    HSF_MAPATTR *out;
    s32 i;

    ctx->mapAttr = NULL;
    ctx->mapAttrNum = 0;
    if (num <= 0) return;

    secBase = ctx->base + ctx->h.sec[FSEC_MAPATTR].ofs;
    poolBase = secBase + (u32)num * FMAPATTR_SIZE;  /* u16 pool, right after all mapAttr headers */
    out = (HSF_MAPATTR *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_MAPATTR) * (u32)num), ctx->mallocTag);
    memset(out, 0, sizeof(HSF_MAPATTR) * (u32)num);

    for (i = 0; i < num; i++) {
        const u8 *rec = secBase + (u32)i * FMAPATTR_SIZE;
        u32 dataElemIdx = be32(rec + FMAPATTR_DATA);
        u32 dataLen = be32(rec + FMAPATTR_DATALEN);
        u16 *data = NULL;

        out[i].minX = bef32(rec + FMAPATTR_MINX);
        out[i].minZ = bef32(rec + FMAPATTR_MINZ);
        out[i].maxX = bef32(rec + FMAPATTR_MAXX);
        out[i].maxZ = bef32(rec + FMAPATTR_MAXZ);
        out[i].dataLen = dataLen;

        /* Plain u16-element index (like HSF_PART.vertex), NOT a symbol-pool
         * index -- MapAttrLoad's own `&data[(u32)mapAttrFile->data]` never
         * goes through SymAt/the symbol table. dataLen is a real, consumed
         * ELEMENT count (game/mapspace.c's MapWallCheck walks exactly this
         * many u16s), so this allocates+converts exactly that many. */
        if (dataLen > 0) {
            data = (u16 *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(u16) * dataLen), ctx->mallocTag);
            {
                u32 k;
                for (k = 0; k < dataLen; k++) {
                    data[k] = be16(poolBase + (dataElemIdx + k) * 2);
                }
            }
        }
        out[i].data = data;
    }
    if (MP6_HSF_VERBOSE_ON()) {
        uint64_t elems = 0;
        for (i = 0; i < num; i++) elems += out[i].dataLen;
        printf("[HSF] mapAttr: %d grids, %llu elements\n", (int)num, (unsigned long long)elems);
    }
    ctx->mapAttr = out;
    ctx->mapAttrNum = num;
}

/* Motion: keyframe animation embedded in the model file (opening camera moves,
 * page turns). Consumed unmodified by Hu3DMotionExec: Hu3DModelCreate wires the
 * embedded motion as the model's motId when motionNum != 0, and objMesh reads
 * mesh.curr instead of mesh.base once it has one.
 *
 * Mirrors game/hsfload.c's MotionLoad family, including its quirks: only
 * fileMotion[0] is processed, and motionNum becomes its track count (consumers
 * only test it for nonzero).
 *
 * Cluster and cluster-weight tracks resolve against LoadClusters' array, -1 on
 * a miss as in FindClusterName. Hu3DMotionExec indexes hsf->cluster[] with it
 * unconditionally, so the hsfmotion.c patch adds the matching bounds check. */

/* Linear name search like hsfload.c's Find*Name, over this model's arrays
 * (the MotionOnly == FALSE case). */
/* A motion resolves every track's target name against the model's names;
 * a linear strcmp search per track made LoadMotion the costliest part of
 * loading a model, so LoadMotion indexes both name arrays once
 * (include/mp6_name_index.h). */
static Mp6NameIndex g_motionObjIndex, g_motionAttrIndex; /* live only inside LoadMotion */

static s32 FindObjIdxByName(const LoadCtx *ctx, const char *name)
{
    s32 i;
    if (g_motionObjIndex.slot) return mp6_name_index_find(&g_motionObjIndex, name);
    for (i = 0; i < ctx->objectNum; i++) {
        if (ctx->object[i].name && strcmp(ctx->object[i].name, name) == 0) return i;
    }
    return -1;
}

static s32 FindAttrIdxByName(const LoadCtx *ctx, const char *name)
{
    s32 i;
    if (g_motionAttrIndex.slot) return mp6_name_index_find(&g_motionAttrIndex, name);
    for (i = 0; i < ctx->attributeNum; i++) {
        if (ctx->attribute[i].name && strcmp(ctx->attribute[i].name, name) == 0) return i;
    }
    return -1;
}

/* One track's curve keys (STEP/LINEAR/BEZIER/BITMAP/CONST) into a native
 * array, the shared switch of hsfload.c's MotionLoad functions. */
static void ResolveTrackCurve(LoadCtx *ctx, const u8 *trackRec, const u8 *poolBase, HSF_TRACK *outTrack)
{
    u16 curveType = be16(trackRec + FTRACK_CURVETYPE);
    u16 numKeyframes = be16(trackRec + FTRACK_NUMKEY);
    u32 rawDataOfs = be32(trackRec + FTRACK_DATA);
    s32 i;

    outTrack->curveType = curveType;
    outTrack->numKeyframes = numKeyframes;

    switch (curveType) {
    case HSF_CURVE_STEP:
    case HSF_CURVE_LINEAR:
        /* HSF_CONSTANT_KEY/HSF_LINEAR_KEY are both plain float[2] -- no
         * pointers inside, file and native strides match exactly (8
         * bytes/key); still need the BE->host float conversion though. */
        if (numKeyframes > 0) {
            /* Tagged like every other allocation here; these untagged curve arrays
                         * leaked 41 MB disc-wide before. */
            float (*data)[2] = (float (*)[2])HuMemDirectMallocNum(
                HEAP_MODEL, (s32)(sizeof(float) * 2 * (u32)numKeyframes),
                ctx->mallocTag);
            const u8 *src = poolBase + rawDataOfs;
            for (i = 0; i < numKeyframes; i++) {
                data[i][0] = bef32(src + (u32)i * FCURVEKEY_STEP_SIZE + 0);
                data[i][1] = bef32(src + (u32)i * FCURVEKEY_STEP_SIZE + 4);
            }
            outTrack->data = data;
        } else {
            outTrack->data = NULL;
        }
        break;

    case HSF_CURVE_BEZIER:
        if (numKeyframes > 0) {
            /* Tagged + NULL-checked -- see the HSF_CURVE_STEP case above. */
            float (*data)[4] = (float (*)[4])HuMemDirectMallocNum(
                HEAP_MODEL, (s32)(sizeof(float) * 4 * (u32)numKeyframes),
                ctx->mallocTag);
            const u8 *src = poolBase + rawDataOfs;
            for (i = 0; i < numKeyframes; i++) {
                data[i][0] = bef32(src + (u32)i * FCURVEKEY_BEZIER_SIZE + 0);
                data[i][1] = bef32(src + (u32)i * FCURVEKEY_BEZIER_SIZE + 4);
                data[i][2] = bef32(src + (u32)i * FCURVEKEY_BEZIER_SIZE + 8);
                data[i][3] = bef32(src + (u32)i * FCURVEKEY_BEZIER_SIZE + 12);
            }
            outTrack->data = data;
        } else {
            outTrack->data = NULL;
        }
        break;

    case HSF_CURVE_BITMAP:
        /* Native HSF_BITMAP_KEY carries a real HSF_BITMAP* (pointer-widened
         * on this 64-bit port, same story as everywhere else in this file)
         * -- the file's own 4-byte "data" slot per key is a raw BITMAP
         * INDEX, resolved against ctx->bitmap exactly like AttributeLoad's
         * own bitmap resolution (already loaded earlier in this same
         * MP6_LoadHSFNative() call). */
        if (numKeyframes > 0) {
            /* Tagged + NULL-checked -- see the HSF_CURVE_STEP case above. */
            HSF_BITMAP_KEY *data = (HSF_BITMAP_KEY *)HuMemDirectMallocNum(
                HEAP_MODEL, (s32)(sizeof(HSF_BITMAP_KEY) * (u32)numKeyframes),
                ctx->mallocTag);
            const u8 *src = poolBase + rawDataOfs;
            for (i = 0; i < numKeyframes; i++) {
                const u8 *krec = src + (u32)i * FCURVEKEY_BITMAP_SIZE;
                s32 bmpId = (s32)be32(krec + 4);
                data[i].time = bef32(krec + 0);
                data[i].data = (bmpId >= 0 && bmpId < ctx->bitmapNum) ? &ctx->bitmap[bmpId] : NULL;
            }
            outTrack->data = data;
        } else {
            outTrack->data = NULL;
        }
        break;

    case HSF_CURVE_CONST:
        /* CONST: the float is stored in the field itself. */
        outTrack->value = bef32(trackRec + FTRACK_DATA);
        break;

    default:
        /* Unrecognized curve type -- leave data/value zeroed (already
         * memset by LoadMotion()) rather than guess; game/hsfmotion.c's own
         * GetCurve()/GetClusterCurve() switches fall through to `return 0;`
         * for any type they don't recognize either, so this stays
         * consistent with real consumer behavior. */
        break;
    }
}

static void LoadMotion(LoadCtx *ctx)
{
    s32 motionSecNum = ctx->h.sec[FSEC_MOTION].num;
    const u8 *secBase;
    const u8 *motRec;
    const u8 *trackArrayBase;
    const u8 *poolBase;
    s32 numTracks;
    HSF_MOTION *motion;
    HSF_TRACK *tracks;
    s32 i;

    ctx->motion = NULL;
    ctx->motionNum = 0;
    if (motionSecNum <= 0) return;

    if (motionSecNum > 1) {
        /* Never observed in any real file this project has inspected --
         * game/hsfload.c's own MotionLoad() only ever processes
         * fileMotion[0] regardless, so this is purely an FYI, not a bug:
         * any motion[1..] entries would be exactly as dead on real
         * hardware as they are here. */
        MP6_LOG_ONCE("HSF", "LoadMotion-multi-motion-section");
    }

    secBase = ctx->base + ctx->h.sec[FSEC_MOTION].ofs;
    motRec = secBase;  /* fileMotion[0] -- see this section's own header comment */
    numTracks = (s32)be32(motRec + FMOT_NUMTRACKS);

    motion = (HSF_MOTION *)HuMemDirectMallocNum(HEAP_MODEL, sizeof(HSF_MOTION), ctx->mallocTag);
    memset(motion, 0, sizeof(HSF_MOTION));
    motion->name = GetStr(ctx, be32(motRec + FMOT_NAME));
    motion->maxTime = bef32(motRec + FMOT_MAXTIME);

    if (numTracks <= 0) {
        ctx->motion = motion;
        ctx->motionNum = 0;  /* mirrors fileMotion->numTracks exactly, see header comment */
        return;
    }

    /* Track array sits right after ALL motionSecNum many HSF_MOTION file
     * records (matches `trackStart = &fileMotion[head.motion.num];` --
     * never read from any "ofs" field, an implicit-placement special case
     * this format's motion section uses, unlike every other section); the
     * shared curve-data pool sits right after that one motion's own
     * numTracks-many HSF_TRACK records (matches `trackData =
     * &trackStart[fileMotion->numTracks];`). */
    trackArrayBase = secBase + (u32)motionSecNum * FMOT_SIZE;
    poolBase = trackArrayBase + (u32)numTracks * FTRACK_SIZE;

    tracks = (HSF_TRACK *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_TRACK) * (u32)numTracks), ctx->mallocTag);
    memset(tracks, 0, sizeof(HSF_TRACK) * (u32)numTracks);
    if (numTracks >= 8) {
        mp6_name_index_build(&g_motionObjIndex, ctx->object, sizeof(HSF_OBJECT), offsetof(HSF_OBJECT, name),
                       ctx->objectNum);
        mp6_name_index_build(&g_motionAttrIndex, ctx->attribute, sizeof(HSF_ATTRIBUTE),
                       offsetof(HSF_ATTRIBUTE, name), ctx->attributeNum);
    }

    for (i = 0; i < numTracks; i++) {
        const u8 *trec = trackArrayBase + (u32)i * FTRACK_SIZE;
        u8 type = trec[FTRACK_TYPE];
        u16 rawTarget = be16(trec + FTRACK_TARGET);
        HSF_TRACK *out = &tracks[i];

        out->type = type;
        out->start = trec[FTRACK_START];

        switch (type) {
        case HSF_TRACK_TRANSFORM:
        case HSF_TRACK_MORPH:
            /* game/hsfload.c's MotionLoadTransform(): only resolved against
             * this model's own object names when it HAS any -- mirrors the
             * original's own `if(objtop)` gate exactly (see this section's
             * own header comment for why leaving the raw string-offset
             * bytes alone in the else-branch, rather than writing -1, is
             * the faithful choice here). */
            if (ctx->objectNum > 0) {
                char *name = GetMotionStr(ctx, rawTarget);
                out->target = (u16)FindObjIdxByName(ctx, name);
            } else {
                out->target = rawTarget;
            }
            /* MotionLoadTransform preserves the on-disk object type.
             * Camera-only motions use index, not a model object lookup,
             * to select tracks in Hu3DCameraMotionExec. */
            out->index = be16(trec + FTRACK_UNION2);
            /* Same bytes as HSF_TRACK_MORPH's own `morphWeight` -- see
             * this section's own header comment; writing through `channel`
             * is byte-identical to writing through `morphWeight`. */
            out->channel = be16(trec + FTRACK_UNION2 + 2);
            break;

        case HSF_TRACK_CLUSTER:
        case HSF_TRACK_CLUSTER_WEIGHT:
            /* Resolve the cluster name to an index (-1 on a miss, like FindClusterName);
                         * the hsfmotion.c and ClusterExec.c patches bounds-check it. */
            {
                char *cname = GetMotionStr(ctx, rawTarget);
                out->cluster = (s16)FindClusterIdxByName(ctx, cname);
            }
            /* clusterWeight (the weight-array index a CLUSTER_WEIGHT track
             * needs) is a plain raw index already on disk, no lookup at
             * all -- copied through unconditionally for CLUSTER tracks too
             * since nothing ever reads it there (matches the original's
             * own in-place "only touch what MotionLoadCluster() actually
             * assigns" behavior). */
            out->clusterWeight = (s32)be32(trec + FTRACK_UNION2);
            break;

        case HSF_TRACK_MATERIAL:
            /* game/hsfload.c's MotionLoadMaterial(): attrIdx is already a
             * real material-array index on disk, no name lookup at all. */
            out->attrIdx = (s16)be16(trec + FTRACK_UNION2);
            out->channel = be16(trec + FTRACK_UNION2 + 2);
            break;

        case HSF_TRACK_ATTRIBUTE:
        {
            /* game/hsfload.c's MotionLoadAttribute(): the raw target/
             * cluster field is checked for -1 FIRST (a real file
             * convention, not a bug); only then is it treated as a string
             * offset and searched against this model's own attribute
             * names -- otherwise the raw on-disk attrIdx bytes are left
             * untouched, matching the original's own in-place behavior. */
            s16 rawCluster = (s16)rawTarget;
            if (rawCluster != -1) {
                char *name = GetMotionStr(ctx, rawTarget);
                out->attrIdx = (s16)FindAttrIdxByName(ctx, name);
            } else {
                out->attrIdx = (s16)be16(trec + FTRACK_UNION2);
            }
            out->cluster = rawCluster;
            out->channel = be16(trec + FTRACK_UNION2 + 2);
            break;
        }

        default:
            /* Unknown track type -- leave target/cluster/attrIdx/channel
             * zeroed (already memset) rather than guess; every consumer
             * switch (Hu3DMotionExec() et al.) already ignores
             * unrecognized types by simply not matching any case. */
            break;
        }

        ResolveTrackCurve(ctx, trec, poolBase, out);
    }

    mp6_name_index_free(&g_motionObjIndex);
    mp6_name_index_free(&g_motionAttrIndex);
    motion->numTracks = numTracks;
    motion->track = tracks;
    ctx->motion = motion;
    ctx->motionNum = numTracks;  /* mirrors fileMotion->numTracks, see this section's own header comment */
}

/* ==========================================================================
 * Top-level entry point.
 * ========================================================================== */

static HSF_DATA *mp6_load_hsf_native(void *dataPtr, char **stringTableOut);

/* MP6_HSF_PROFILE=1 (with MP6_LOAD_TRACE=1): game-thread time per loader
 * stage, printed after each [MP6-LOAD] line (mp6_hsf_profile_flush). */
#define hsf_stage(stage) ((void)0)


int mp6_hsf_preflight_bytes(const void *data, size_t capacity, Mp6HsfPreflight *out)
{
    MP6HsfValidated v;
    if (!mp6_hsf_preflight(data, capacity, &v, NULL, 0)) return 0;
    out->logicalSize = v.logicalSize;
    out->stringOffset = v.stringOffset;
    out->stringSize = v.stringSize;
    out->oobFaceCorners = v.oobFaceCorners;
    return 1;
}

HSF_DATA *MP6_LoadHSFNative(void *dataPtr, char **stringTableOut)
{
    return mp6_load_hsf_native(dataPtr, stringTableOut);
}

/* The result decode-ahead's worker computed for the buffer it just filled.
 * MP6_HSF_AHEAD_VERIFY=1 also runs the game-thread check and compares. */
static int mp6_hsf_ahead_checked(const u8 *base, uint32_t capacity, MP6HsfValidated *validated)
{
    Mp6HsfPreflight ahead;
    if (!mp6_decode_ahead_hsf_preflight(base, capacity, &ahead)) return 0;
    validated->logicalSize = (size_t)ahead.logicalSize;
    validated->stringOffset = ahead.stringOffset;
    validated->stringSize = ahead.stringSize;
    validated->oobFaceCorners = ahead.oobFaceCorners;
    return 1;
}

static HSF_DATA *mp6_load_hsf_native(void *dataPtr, char **stringTableOut)
{
    const u8 *base = (const u8 *)dataPtr;
    uint32_t capacity;
    MP6HsfValidated validated;
    char validationWhy[160];
    LoadCtx ctx;
    HSF_DATA *hsf;
    s32 realCenvNum, realClusterNum, realShapeNum, realSkeletonNum;
    s32 realMotionNum, realMapAttrNum, realPartNum, realMatrixNum;
    s32 sceneNum;

    MP6_LOG_ONCE("HSF", "LoadHSF-native");

    memset(&ctx, 0, sizeof(ctx));
    if (stringTableOut != NULL) *stringTableOut = NULL;

    /* No byte is read until the pointer is proved to be the base of a live
     * game-heap allocation.  The preflight then narrows the rounded allocator
     * capacity to the string table's checked end (the serialized HSF logical
     * length) and validates every section/nested pool/allocation cardinality.
     * Invalid input returns a complete inert root, never a half-published
     * graph. */
    hsf_stage(-1);
    capacity = mp6_heap_block_data_size(base);
    if (mp6_hsf_ahead_checked(base, capacity, &validated)) {
        /* decode-ahead's worker already checked these exact bytes */
    } else if (!mp6_hsf_preflight(base, (size_t)capacity, &validated,
                                  validationWhy, sizeof(validationWhy))) {
        /* capacity is logged so a rejection can be attributed to a specific
         * disc file offline (re-run the preflight over the corpus, match on
         * size) -- the reject line itself has no filename to give: the game
         * hands this loader only a decoded heap pointer. */
        fprintf(stderr, "[HSF] rejected malformed decoded model: %s (capacity=%u)\n",
                validationWhy[0] ? validationWhy : "unknown validation failure",
                (unsigned)capacity);
        fflush(stderr);
        return MakeInertHSF(base, (size_t)capacity);
    }

    hsf_stage(HSF_ST_PREFLIGHT);
    ctx.base = base;
    ctx.fileSize = validated.logicalSize;
    ReadHeader(base, &ctx.h);

    realCenvNum = ctx.h.sec[FSEC_CENV].num;
    ctx.normalIsFloat = (realCenvNum > 0);

    /* Allocate the outer struct FIRST, so its own address is known BEFORE
     * any sub-allocation happens -- every HuMemDirectMallocNum call inside
     * the LoadXxx helpers below tags its allocation with ctx.mallocTag, so
     * Hu3DModelKill's existing bulk free can find and reclaim it later.
     * See LoadCtx's own mallocTag comment above for the full story. */
    hsf = (HSF_DATA *)HuMemDirectMallocNum(HEAP_MODEL, sizeof(HSF_DATA), ctx.mallocTag);
    memset(hsf, 0, sizeof(HSF_DATA));
    ctx.mallocTag = (u32)mp6_heap_pointer_tag(hsf);

    LoadPalettes(&ctx);
    LoadBitmaps(&ctx);
    hsf_stage(HSF_ST_TEXTURES);
    LoadMaterials(&ctx);
    LoadAttributes(&ctx);
    LoadVertexArrays(&ctx);
    LoadNormalArrays(&ctx);
    LoadSTArrays(&ctx);
    LoadColorArrays(&ctx);
    hsf_stage(HSF_ST_ARRAYS);
    LoadFaceGroups(&ctx);
    hsf_stage(HSF_ST_FACES);
    LoadCenv(&ctx);    /* before LoadObjects, so each mesh can resolve its cenv pointer */
    hsf_stage(HSF_ST_CENV);
    LoadObjects(&ctx);
    hsf_stage(HSF_ST_OBJECTS);

    /* Part before cluster (cluster references parts); both before motion
     * (motion CLUSTER tracks resolve cluster names). Same dependency order
     * game/hsfload.c's own LoadHSF() uses. */
    LoadParts(&ctx);
    LoadClusters(&ctx);
    LoadShapes(&ctx);
    LoadSkeleton(&ctx);  /* needed by InitEnvelope's bind-pose matching (called at end) */
    hsf_stage(HSF_ST_DEFORM);
    LoadMotion(&ctx);  /* needs ctx->object/ctx->attribute/ctx->cluster loaded above */
    hsf_stage(HSF_ST_MOTION);
    LoadMatrix(&ctx);  /* needs ctx->object (mesh count) for the palette-size estimate */
    LoadMapAttr(&ctx);  /* independent of every other section */

    /* Scene (fog) -- cheap, always safe, no stub-tolerance needed. */
    sceneNum = ctx.h.sec[FSEC_SCENE].num;
    ctx.sceneNum = 0;
    ctx.scene = NULL;
    if (sceneNum > 0) {
        const u8 *rec = base + ctx.h.sec[FSEC_SCENE].ofs;
        HSF_SCENE *scene = (HSF_SCENE *)HuMemDirectMallocNum(HEAP_MODEL, (s32)(sizeof(HSF_SCENE) * (u32)sceneNum), ctx.mallocTag);
        s32 si;
        for (si = 0; si < sceneNum; si++) {
            const u8 *srec = rec + (u32)si * FSCENE_SIZE;
            scene[si].fogType = (GXFogType)be32(srec + FSCENE_FOGTYPE);
            scene[si].fogStart = bef32(srec + FSCENE_FOGSTART);
            scene[si].fogEnd = bef32(srec + FSCENE_FOGEND);
            scene[si].fogColor.r = srec[FSCENE_FOGCOLOR + 0];
            scene[si].fogColor.g = srec[FSCENE_FOGCOLOR + 1];
            scene[si].fogColor.b = srec[FSCENE_FOGCOLOR + 2];
            scene[si].fogColor.a = srec[FSCENE_FOGCOLOR + 3];
        }
        ctx.scene = scene;
        ctx.sceneNum = sceneNum;
    }

    /* Reports the real on-file deform-section counts for visibility (see
     * LoadMapAttr()'s own header comment for why mapAttr is not a
     * rendering concern). */
    realClusterNum = ctx.h.sec[FSEC_CLUSTER].num;
    realShapeNum = ctx.h.sec[FSEC_SHAPE].num;
    realSkeletonNum = ctx.h.sec[FSEC_SKELETON].num;
    realMotionNum = ctx.h.sec[FSEC_MOTION].num;
    realMapAttrNum = ctx.h.sec[FSEC_MAPATTR].num;
    realPartNum = ctx.h.sec[FSEC_PART].num;
    realMatrixNum = ctx.h.sec[FSEC_MATRIX].num;
    if (MP6_HSF_VERBOSE_ON() &&
        (realCenvNum > 0 || realClusterNum > 0 || realSkeletonNum > 0 || realMatrixNum > 0 || realMapAttrNum > 0)) {
        printf("[HSF] deform sections (magic=%.8s): cenv=%d cluster=%d skeleton=%d matrix=%d part=%d "
               "shape=%d motion=%d mapAttr=%d ALL real\n",
               ctx.h.magic, realCenvNum, realClusterNum, realSkeletonNum, realMatrixNum,
               realPartNum, realShapeNum, realMotionNum, realMapAttrNum);
        fflush(stdout);
    }

    /* hsf was already allocated + zeroed near the top of this function
     * (see the mallocTag allocation comment there) -- just populate it now
     * that every LoadXxx helper above has filled in the matching ctx.*
     * fields. */
    memcpy(hsf->magic, ctx.h.magic, 8);
    hsf->scene = ctx.scene;           hsf->sceneNum = (s16)ctx.sceneNum;
    hsf->attribute = ctx.attribute;   hsf->attributeNum = (s16)ctx.attributeNum;
    hsf->material = ctx.material;     hsf->materialNum = (s16)ctx.materialNum;
    hsf->vertex = ctx.vertex;         hsf->vertexNum = (s16)ctx.vertexNum;
    hsf->normal = ctx.normal;         hsf->normalNum = (s16)ctx.normalNum;
    hsf->st = ctx.st;                 hsf->stNum = (s16)ctx.stNum;
    hsf->color = ctx.color;           hsf->colorNum = (s16)ctx.colorNum;
    hsf->face = ctx.face;             hsf->faceNum = (s16)ctx.faceNum;
    hsf->bitmap = ctx.bitmap;         hsf->bitmapNum = (s16)ctx.bitmapNum;
    hsf->palette = ctx.palette;       hsf->paletteNum = (s16)ctx.paletteNum;
    hsf->root = ctx.root;
    hsf->object = ctx.object;         hsf->objectNum = (s16)ctx.objectNum;
    hsf->cenv = ctx.cenv;             hsf->cenvNum = (s16)ctx.cenvNum;         /* see LoadCenv() */
    hsf->skeleton = ctx.skeleton;     hsf->skeletonNum = (s16)ctx.skeletonNum; /* see LoadSkeleton() */
    hsf->cluster = ctx.cluster;       hsf->clusterNum = (s16)ctx.clusterNum;  /* see LoadClusters() */
    hsf->part = ctx.part;             hsf->partNum = (s16)ctx.partNum;        /* see LoadParts() */
    hsf->shape = ctx.shape;           hsf->shapeNum = (s16)ctx.shapeNum;      /* see LoadShapes() */
    hsf->motion = ctx.motion;         hsf->motionNum = (s16)ctx.motionNum;  /* see LoadMotion() */
    hsf->mapAttr = ctx.mapAttr;       hsf->mapAttrNum = (s16)ctx.mapAttrNum;  /* see LoadMapAttr() */
    hsf->matrix = ctx.matrix;         hsf->matrixNum = (s16)ctx.matrixNum;    /* see LoadMatrix() */

    hsf_stage(HSF_ST_MATRIX);
    InitEnvelope(hsf);  /* does real skeletal-envelope setup when hsf->cenvNum != 0 */
    hsf_stage(HSF_ST_ENVELOPE);

    if (MP6_HSF_VERBOSE_ON()) {
        printf("[HSF] loaded magic=%.8s scene=%d material=%d attribute=%d vertex=%d normal=%d "
               "st=%d color=%d face=%d object=%d bitmap=%d palette=%d cluster=%d part=%d shape=%d root=%p\n",
               ctx.h.magic, ctx.sceneNum, ctx.materialNum, ctx.attributeNum, ctx.vertexNum,
               ctx.normalNum, ctx.stNum, ctx.colorNum, ctx.faceNum, ctx.objectNum, ctx.bitmapNum,
               ctx.paletteNum, ctx.clusterNum, ctx.partNum, ctx.shapeNum, (void *)ctx.root);
        fflush(stdout);
    }

    /* Publish the legacy hsfload.c StringTable side effect only after the
     * entire input graph has passed preflight and the native graph is fully
     * constructed.  A rejected file leaves the caller's global NULL. */
    if (stringTableOut != NULL && validated.stringSize != 0) {
        *stringTableOut = (char *)(base + validated.stringOffset);
    }

    return hsf;
}
