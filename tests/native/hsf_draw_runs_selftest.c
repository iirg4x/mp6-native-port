#include <assert.h>
#include <stdint.h>

typedef int32_t s32;
typedef int64_t s64;
typedef uint16_t u16;
typedef uint32_t u32;
typedef struct { u16 type, mat; } HSF_FACE;
typedef struct { s32 dlOfs, dlSize; u16 polyCnt; u32 flags; } HSF_DRAWDATA;

#include "mp6_hsf_strip_runs.h"

static void assert_run(const HSF_DRAWDATA *data, const HSF_FACE *face, int remaining,
                       int faces, int batches, u32 bytes)
{
    const Mp6HsfDrawRun run = mp6HsfDrawRun(data, face, remaining);
    assert(run.faces == faces && run.batches == batches);
    assert(mp6HsfDrawBytes(data, 0, run.batches) == bytes);
}

int main(void)
{
    const HSF_FACE faces[] = {
        {2, 0}, {2, 0}, {4, 0}, {3, 0}, {3, 0},
        {4, 0}, {4, 0}, {4, 0}, {2, 1},
    };
    HSF_DRAWDATA data[] = {
        {0, 32, 2, 0}, {32, 96, 10, 0}, {128, 64, 2, 0},
        {192, 64, 20, 2}, {256, 32, 1, 2}, {320, 32, 1, 2}, {352, 32, 1, 2},
    };

    /* Existing records start with just their display-list layout flag. A
     * strip always covers one HSF record regardless of its triangle count. */
    assert_run(data, faces, 9, 2, 1, 32);
    assert_run(data + 1, faces + 2, 7, 1, 1, 96);

    mp6HsfAnnotateDrawRuns(faces, 9, data, 7, 384);

    /* Preserve independent GX primitives, including padding and the
     * original draw entries, while replaying the consecutive byte spans. */
    assert_run(data, faces, 9, 5, 3, 192);
    assert_run(data + 1, faces + 2, 7, 1, 1, 96);
    assert_run(data + 2, faces + 3, 6, 2, 1, 64);
    assert_run(data + 3, faces + 5, 4, 2, 2, 96);
    assert_run(data + 5, faces + 7, 2, 1, 1, 32);
    assert_run(data + 6, faces + 8, 1, 1, 1, 32);
    assert_run(data, faces, 3, 2, 1, 32);
    assert(data[0].dlOfs == 0 && data[0].dlSize == 32 && data[0].polyCnt == 2);
    assert(data[1].dlOfs == 32 && data[1].dlSize == 96 && data[1].polyCnt == 10);
    assert(data[3].polyCnt == 20 && (data[3].flags & MP6_HSF_DRAW_FLAGS) == 2);

    const HSF_FACE strips[] = {{4, 0}, {4, 0}};
    HSF_DRAWDATA truncated[] = {{0, 32, 1, 0}, {32, 32, 1, 0}};
    mp6HsfAnnotateDrawRuns(strips, 2, truncated, 2, 48);
    assert_run(truncated, strips, 2, 1, 1, 32);

    const HSF_FACE unusual[] = {{0x14, 0}, {4, 0}, {4, 0}};
    HSF_DRAWDATA afterUnusual[] = {{0, 32, 2, 0}, {32, 32, 1, 0}, {64, 32, 1, 0}};
    mp6HsfAnnotateDrawRuns(unusual, 3, afterUnusual, 3, 96);
    assert_run(afterUnusual, unusual, 3, 2, 1, 32);
    assert_run(afterUnusual + 1, unusual + 1, 2, 1, 1, 32);
    return 0;
}
