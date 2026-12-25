"""Exercise recovered gameplay paths with deterministic rolls and resource stubs."""
import unittest

from tests.native_gameplay import function, run_c


class MinigameInputs(unittest.TestCase):
    def test_look_ahead_all_difficulty_rolls(self):
        decision = function('REL/m630dll/game.c', 'fn_1_52F4')
        declarations = decision[decision.index('int k;'):decision.index('int stick[')]
        selection = decision[decision.index('base = lbl_'):decision.index('count = 0;')]
        run_c(self, r'''
#include <assert.h>
typedef unsigned int u32;
typedef struct { float x, y, z; } HuVecF;
static struct { int difficulty; } lbl_1_bss_174[1];
static struct { HuVecF pos; } lbl_1_bss_754[1];
static int calls, rollValue, randomLimit, low;
static int frandmod(int n) {
    if (++calls == 1) { assert(n == 100); return rollValue; }
    assert(calls == 2);
    randomLimit = n;
    return low ? 0 : n - 1;
}
static float pick(int player) {
''' + declarations + selection + r'''
    return lookAhead;
}
int main(void) {
    const int upper[4][4] = {{0,5,35,85},{0,10,50,90},{5,20,70,100},{20,50,80,100}};
    const int limit[] = {1000,800,600,400,250,100};
    int misses = 0;
    for (int d = 0; d < 4; ++d) {
        lbl_1_bss_174[0].difficulty = d;
        for (rollValue = 0; rollValue < 100; ++rollValue) {
            int k = 0;
            while (k < 4 && rollValue >= upper[d][k]) ++k;
            misses += (k == 4);
            for (low = 0; low < 2; ++low) {
                calls = randomLimit = 0;
                float z = low ? 321.5f : -720.25f;
                lbl_1_bss_754[0].pos.z = z;
                float distance = pick(0) - z;
                if (k == 4) {
                    assert(distance == 100 && calls == 1);
                } else {
                    assert(calls == 2 && randomLimit == limit[k]);
                    assert(distance == (low ? limit[k+1] : limit[k]-1));
                }
            }
        }
    }
    assert(misses == 25);
    return 0;
}
''')

    def test_particle_owner_list_reuse(self):
        functions = [
            function('REL/m642dll/resource.c', 'fn_1_82D4'),
            function('REL/m658dll/math_camera.c', 'fn_1_6180'),
        ]
        run_c(self, r'''
#include <assert.h>
#include <string.h>
typedef int s32, ANIMDATA, M642ParticleConfig, M658ParticleConfig;
typedef struct { int flags, resource, count, blendMode, model; ANIMDATA *anim, *animation; }
    Owner, M642ParticleOwner, M658ParticleOwner;
typedef struct { float scale; } HU3D_PARTICLE_DATA;
typedef struct { int emitCnt, count, maxCnt; void *work; HU3D_PARTICLE_DATA data[4]; } HU3D_PARTICLE;
static struct { HU3D_PARTICLE *hookData; } lbl_802C01C8[8];
static HU3D_PARTICLE particles[8];
static int loads, pools, allocations, fail, buffers[8][4], images[8], modes[8];
enum { M658_PARTICLE_OWNER_REUSE_RESOURCE_FLAG=1, M658_PARTICLE_OWNER_REUSE_CONFIG_FLAG=2,
       fn_1_78A0=1, fn_1_5780=2 };
static void *fn_80008DD0(int id, int heap, int type) {
    assert(id > 0 && id < 8 && heap == 0x10000000 && type == 2);
    ++loads;
    return id == 7 ? NULL : &images[id];
}
static ANIMDATA *HuSprAnimRead(void *p) { assert(p); return p; }
static void *HuMemDirectMallocNum(int heap, size_t size, int tag) {
    assert(!heap && tag == 0x10000000);
    assert(size > 0 && size <= sizeof(buffers[0]));
    if (fail) { fail = 0; return NULL; }
    int *buffer = buffers[allocations++];
    memset(buffer, 0x55, sizeof(buffers[0]));
    return buffer;
}
static int fn_8003216C(ANIMDATA *a, int count) {
    assert(a != NULL && count > 0 && count <= 4 && pools < 8);
    HU3D_PARTICLE *p = lbl_802C01C8[pools].hookData = &particles[pools];
    p->maxCnt = count;
    p->emitCnt = 2;
    for (int i = 0; i < count; ++i) p->data[i].scale = 99;
    return pools++;
}
static void fn_8003269C(int model, int mode) { modes[model] = mode; }
static void fn_800326D0(int model, int hook) { assert(hook == 1 || hook == 2); }
''' + '\n'.join(functions) + r'''
static void check(void (*load)(Owner *)) {
    loads = pools = allocations = 0;
    Owner list[] = {{3,0},{0,1,2,8},{1,0},{3,0},{2,2,4,6},{3,0},{2,3,2,4},
                    {0,7,2},{1,0},{0,4,0},{0,5,8192},{0,-1,0,0,91}};
    load(list);
    assert(list[0].model == -1 && loads == 6 && pools == 6 && allocations == 3);
    for (int i = 0; i < 6; ++i) {
        assert(list[i+1].model == i && particles[i].count == 1 && !particles[i].emitCnt);
        assert(modes[i] == (i < 3 ? 8 : i < 5 ? 6 : 4));
        assert(particles[i].work == buffers[i == 0 ? 0 : i < 3 ? 1 : 2]);
        for (int j = 0; j < particles[i].maxCnt; ++j) {
            assert(particles[i].data[j].scale == 0 && !((int*)particles[i].work)[j]);
        }
    }
    for (int i = 7; i <= 10; ++i) assert(list[i].model == -1);
    assert(list[11].model == 91);
    Owner next[] = {{3,0},{0,1,2},{3,0},{0,-1}};
    fail = 1;
    load(next);
    assert(next[0].model == -1 && next[1].model == -1 && next[2].model == 6);
    assert(allocations == 4 && particles[6].work == buffers[3]);
}
int main(void) {
    check(fn_1_82D4);
    check(fn_1_6180);
    return 0;
}
''')


if __name__ == '__main__':
    unittest.main()
