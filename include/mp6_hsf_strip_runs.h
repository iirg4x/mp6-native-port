/* Included by hsfdraw after the retail HSF types. */
#pragma once

/* The retail builder only sets the low NBT flag in HSF_DRAWDATA. Keep the
 * low bits and the per-list sizes and counts for readers of individual
 * batches. Older draw data has zeroes in both run fields. */
enum {
    MP6_HSF_DRAW_FLAGS = 3,
    MP6_HSF_RUN_FACE_SHIFT = 2,
    MP6_HSF_RUN_FACE_MAX = 0x3fff,
    MP6_HSF_RUN_BATCH_SHIFT = 16,
};

typedef struct {
    int faces;
    int batches;
} Mp6HsfDrawRun;

static void mp6HsfAnnotateDrawRuns(const HSF_FACE *face, int remaining,
                                   HSF_DRAWDATA *data, int batchCount, s32 size)
{
    for (int batch = 0; batch < batchCount && remaining > 0;) {
        const int type = face->type;
        /* The base renderer advances unusual face encodings using its
         * original counters. Their following entries cannot share a run. */
        if (type < 2 || type > 4) return;
        int faces = type == 4 ? 1 : data[batch].polyCnt;
        int batches = 1;
        if (faces <= 0 || faces > remaining) return;
        if (data[batch].dlOfs >= 0 && data[batch].dlSize > 0) {
            for (; batch + batches < batchCount && faces < remaining; ++batches) {
                const HSF_FACE *nextFace = face + faces;
                const int nextType = nextFace->type;
                const HSF_DRAWDATA *next = &data[batch + batches];
                const HSF_DRAWDATA *previous = next - 1;
                const int nextFaces = nextType == 4 ? 1 : next->polyCnt;
                if (nextType < 2 || nextType > 4 ||
                    (nextFace->mat & 0xfff) != (face->mat & 0xfff) ||
                    (next->flags & MP6_HSF_DRAW_FLAGS) != (data[batch].flags & MP6_HSF_DRAW_FLAGS) ||
                    nextFaces <= 0 || nextFaces > remaining - faces ||
                    nextFaces > MP6_HSF_RUN_FACE_MAX - faces ||
                    next->dlOfs < 0 || next->dlSize <= 0 ||
                    (s64)previous->dlOfs + previous->dlSize != next->dlOfs ||
                    (s64)next->dlOfs + next->dlSize > size) break;
                faces += nextFaces;
            }
        }
        if (batches > 1) {
            data[batch].flags |= ((u32)faces << MP6_HSF_RUN_FACE_SHIFT) |
                                 ((u32)batches << MP6_HSF_RUN_BATCH_SHIFT);
        }
        batch += batches;
        face += faces;
        remaining -= faces;
    }
}

static inline Mp6HsfDrawRun mp6HsfDrawRun(const HSF_DRAWDATA *data, const HSF_FACE *face,
                                        int remaining)
{
    const int batches = data->flags >> MP6_HSF_RUN_BATCH_SHIFT;
    const int faces = (data->flags >> MP6_HSF_RUN_FACE_SHIFT) & MP6_HSF_RUN_FACE_MAX;
    if (batches > 1 && batches <= faces && faces <= remaining)
        return (Mp6HsfDrawRun){faces, batches};
    return (Mp6HsfDrawRun){face->type == 4 ? 1 : data->polyCnt, 1};
}

static inline u32 mp6HsfDrawBytes(const HSF_DRAWDATA *data, int batch, int batches)
{
    if (batches <= 1) return data[batch].dlSize;
    const HSF_DRAWDATA *last = &data[batch + batches - 1];
    /* The intervening NOP padding and every GXBegin remain part of the
     * range. Triangles, quads and strips retain their own topology. */
    return last->dlOfs + last->dlSize - data[batch].dlOfs;
}
