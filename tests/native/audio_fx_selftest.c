/* Exercise the real group span checks and sparse FX index with an in-memory
 * big-endian bank. Only the macro walk is stubbed. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int BOOL;
enum { FALSE, TRUE };
typedef struct { int segCount; } Mp6MsmSeEnv;
#include "fx_types.inc"

static unsigned be16(const uint8_t *p) { return p[0] * 256u + p[1]; }
static unsigned be32(const uint8_t *p) { return be16(p) * 65536u + be16(p + 2); }
static BOOL msm_resolve_first_sample(MsmSeGroup *grp, uint16_t objId, int key,
                                     int depth, uint16_t *sample, MsmMacroScan *life)
{
    assert(grp && depth == 4 && key == 61);
    if (!objId) return FALSE;
    *sample = objId;
    life->lifeMs = 120;
    life->keyGroup = 9;
    life->env.segCount = (objId == 0x3456);
    return TRUE;
}
#include "fx_subject.inc"

int main(void)
{
    _Static_assert(sizeof(MsmFxEntry) == 12, "FX index size");
    /* The four records use the same key but distinct limits, priorities and
     * macros. The second macro cannot resolve and must leave no stale row. */
    uint8_t bank[8 + 40 + 4 + 40] = {
        [8 + 7] = 1, [8 + 31] = 40, [8 + 41] = 4,
        [8 + 44] = 0x10, 1, 0x12, 0x34, 16, 99, 28, 64, 61, 0,
                   0x10, 2,    0,    0,  2, 98, 28, 64, 61, 0,
                   0x10, 3, 0x34, 0x56,  4, 97, 28, 64, 61, 0,
                   0x10, 4, 0x56, 0x78,  0, 96, 28, 64, 61, 0
    };
    MsmSeGroup grp = { .blob = bank, .blobSize = sizeof(bank), .projOfs = 8 };
    resolve_fx_table(&grp, 0);
    assert(!grp.parseError && grp.fxCount == 3);
    assert(grp.fx[0].fxId == 0x1001 && grp.fx[0].maxVoices == 16);
    assert(grp.fx[1].fxId == 0x1003 && grp.fx[1].maxVoices == 4);
    assert(grp.fx[2].fxId == 0x1004 && grp.fx[2].maxVoices == 0);
    assert(grp.fx[1].sampleId == 0x3456 && grp.fx[1].keyGroup == 9 && grp.fx[1].lifeMs == 120);
    assert(grp.fxEnvCount == 1 && grp.fxEnv[0].fxIndex == 1);
    free(grp.fx);
    free(grp.fxEnv);

    MsmSeGroup partial = { .blob = bank, .blobSize = sizeof(bank) - 1, .projOfs = 8 };
    resolve_fx_table(&partial, 0);
    assert(partial.parseError && !partial.fxCount && !partial.fx && !partial.fxEnv);
    return 0;
}
