"""Native tests for board timing, particle sorting and the remaining inline labels."""
import unittest

from tests.native_gameplay import function, source, run_c
from tests.test_native_modes import function_body


class BoardEffectInputs(unittest.TestCase):
    def test_sort_capacity_order_and_color_ownership(self):
        effect = source('board/effect.c')
        declarations = effect[effect.index('#define MB_EFFECT_COLOR_BUFFER_BYTES'):]
        declarations = declarations[:declarations.index('static OMOBJ')]
        run_c(self, r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef int32_t s32;
typedef uint32_t u32;
enum { HEAP_HEAP=0 };
static int allocations, frees, fail;
static void *HuMemDirectMallocNum(int heap, size_t bytes, int tag) {
    if (fail) return NULL;
    ++allocations;
    return malloc(bytes);
}
static void HuMemDirectFree(void *p) { ++frees; free(p); }
static void *fadeOMObj, *confettiOMObj;
''' + declarations + '\n'.join(function_body(effect, name) for name in (
            'ParticleSortReserve', 'mbEffInit', 'mbEffClose', 'ParticleSortEntryCopy',
            'ParticleColorCopy')) + r'''
static int keys[8192], seen[8192];
static uint32_t seed = 71;
static void check(int n, int pattern) {
    assert(n <= tempColorNum);
    memset(seen, 0, sizeof(seen));
    for (int i=0; i<n; ++i) {
        seed = seed * 1664525u + 1013904223u;
        int key = pattern == 0 ? (int)seed : pattern == 1 ? i : pattern == 2 ? -i :
                  pattern == 3 ? (int)(seed % 3) : pattern == 4 ? 0 :
                  (i & 1) ? INT32_MIN : INT32_MAX;
        keys[i] = key;
        tempColorBuf[i] = (PARTICLECOLORSORT){key, i};
    }
    ParticleColorCopy(tempColorBuf, n);
    for (int i=0; i<n; ++i) {
        PARTICLECOLORSORT p = tempColorBuf[i];
        assert(p.index < (unsigned)n && !seen[p.index]++ && p.key == keys[p.index]);
        if (i) assert(tempColorBuf[i-1].key <= p.key);
    }
}
int main(void) {
    ParticleColorCopy(NULL, 0);
    mbEffInit();
    assert(tempColorBuf && tempColorNum == 2048 && allocations == 1);
    PARTICLECOLORSORT *old = tempColorBuf;
    ParticleSortReserve(64);
    fail = 1;
    ParticleSortReserve(2049);
    assert(tempColorBuf == old && tempColorNum == 2048 && !frees);
    fail = 0;
    for (int p=0; p<=5; ++p) {
        for (int n=0; n<200; ++n) check(n, p);
        check(2048, p);
    }
    ParticleSortReserve(8192);
    for (int p=0; p<=5; ++p) { check(2049, p); check(8192, p); }
    assert(allocations == 2 && frees == 1);
    mbEffClose();
    mbEffClose();
    assert(!tempColorBuf && !tempColorNum && frees == allocations);
    return 0;
}
''')

    def test_movement_and_bank_award(self):
        trap = source('board/captrap.c')
        self.assertNotIn('(char *)mbev_CapBiriQShockDelayGet', trap)
        trap = trap[trap.index('static int ev_CapMasuNumGet(int playerNo)\n{'):]
        pause = function('board/pause.c', 'PauseSingleMGTypeSet')
        self.assertIn('mp6_board_window_insert_text(work->mgWin[i & 1], " "', pause)
        self.assertNotIn('(u32)" "', pause)
        run_c(self, r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int16_t s16, HUWINID;
typedef struct { float x,y; } HuVec2f;
typedef struct { int _unk08; } Player;
static Player hero;
static int delay;
static Player *mbPlayerWorkGet(int n) { assert(n == 1); return &hero; }
static int mbev_CapBiriQShockDelayGet(int n) { assert(n == 1); return delay; }
static char bankAwardMes[8], label[8];
enum { HUWIN_NONE=-1, MESS_MPSYSTEM_MES_BANK_AWARD=11 };
#define HuWinInit(n) ((void)0)
#define HuWinExOpen(n) ((void)0)
#define HuWinExClose(n) ((void)0)
#define HuWinExKill(n) ((void)0)
#define HuWinMesSet(n,m) ((void)0)
#define HuWinMesWait(n) ((void)0)
#define HuWinExCreateFrame(...) 15
#define HuWinMesMaxSizeGet(...) ((void)0)
static void mp6_window_measure_insert_text(const char *s, int pos) {
    assert(pos == 0 && s == bankAwardMes); strcpy(label, s);
}
static void mp6_window_insert_text(int id, const char *s, int pos) {
    assert(id == 15 && !pos && s == bankAwardMes && !strcmp(s,label));
}
''' + function_body(trap, 'ev_CapMasuNumGet') + '\n' + function(
            'game/saveload.c', 'SLBankAwardExec') + r'''
int main(void) {
    for (int n=-10; n<=120; ++n) {
        hero._unk08 = n;
        for (delay=0; delay<90; ++delay) assert(ev_CapMasuNumGet(1) == n + delay);
    }
    assert(SLBankAwardExec(0) == 15 && !strcmp(label,"0"));
    assert(SLBankAwardExec(712) == 15 && !strcmp(label,"712"));
    assert(SLBankAwardExec(32767) == 15 && !strcmp(label,"9999"));
    return 0;
}
''')


if __name__ == '__main__':
    unittest.main()
