"""Check teardown against the game's patched result and sprite code."""
import unittest

from tests.native_gameplay import function, run_c


class ResultLifetime(unittest.TestCase):
    def test_team_stops_before_cleanup_and_save(self):
        path = 'REL/resultDll/team_results.c'
        parent = function(path, 'fn_1_49C4')
        worker = function(path, 'fn_1_4D48')
        self.assertLess(parent.index('lbl_1_bss_620 = 1;'), parent.index('fn_8000DAC0(fn_1_4D48'))
        self.assertLess(parent.index('lbl_1_bss_620 = 0;'), parent.index('fn_1_60F8();'))
        self.assertLess(parent.index('fn_1_60F8();'), parent.index('fn_1_4694();'))
        self.assertEqual(parent.count('fn_1_4694();'), 1)
        self.assertIn('while (lbl_1_bss_620 != 0)', worker)
        self.assertIn('HuPrcEnd();', worker)

    def test_group_and_animation_release_once(self):
        manager = '\n'.join(function('game/sprman.c', name) for name in
                            ('HuSprGrpCreate', 'HuSprGrpMemberSet', 'HuSprGrpMemberKill', 'HuSprGrpKill'))
        run_c(self, r'''
#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
typedef int16_t s16, HUSPR_GROUPID, HUSPRID;
enum { HUSPR_NONE=-1, HUSPR_GROUP_NONE=-1, HUSPR_MAX=8, HUSPR_GROUP_MAX=2, HEAP_HEAP=0 };
typedef struct { float x,y; } Point;
typedef struct { HUSPRID *sprId; s16 sprNum; Point pos,scale,center; float zRot; } HUSPR_GROUP;
HUSPR_GROUP HuSprGrpData[HUSPR_GROUP_MAX];
typedef struct { s16 groupMemberIndex,animationSlot; } ESPRITE;
ESPRITE esprite[HUSPR_MAX];
struct { unsigned referenceCount; } espanim[HUSPR_MAX];
s16 gid;
int fail,killed,freed,invalidated;
void *HuMemDirectMalloc(int heap, size_t bytes) { return fail ? NULL : malloc(bytes); }
void HuMemDirectFree(void *ptr) { assert(ptr); ++freed; free(ptr); }
void HuSprKill(s16 sprite) { assert(sprite==3 || sprite==4); ++killed; }
void mp6_widescreen_esp_scroll_invalidate(s16 group) {
    assert(group==gid && HuSprGrpData[group].sprNum>0);
    ++invalidated;
}
''' + manager + '\n' + function('game/esprite.c', 'espKill') + r'''
int main(void) {
    fail=1;
    assert(HuSprGrpCreate(4)==HUSPR_GROUP_NONE);
    fail=0;
    assert(HuSprGrpCreate(0)==HUSPR_GROUP_NONE);
    gid=HuSprGrpCreate(4);
    assert(gid==0);
    HuSprGrpMemberSet(gid,-1,3);
    HuSprGrpMemberSet(-1,1,3);
    HuSprGrpMemberSet(gid,1,3);
    HuSprGrpMemberSet(gid,2,4);
    esprite[1]=(ESPRITE){1,0};
    esprite[2]=(ESPRITE){2,0};
    espanim[0].referenceCount=2;
    espKill(1); espKill(1); espKill(-1); espKill(HUSPR_MAX);
    assert(killed==1 && espanim[0].referenceCount==1);
    espKill(2);
    assert(killed==2 && espanim[0].referenceCount==0);
    HuSprGrpKill(gid); HuSprGrpKill(gid); HuSprGrpKill(-1); HuSprGrpKill(HUSPR_GROUP_MAX);
    HuSprGrpMemberKill(gid,0);
    assert(!HuSprGrpData[gid].sprId && !HuSprGrpData[gid].sprNum);
    assert(killed==2 && freed==1 && invalidated==1);
}
''')

    def test_pre_turn_result_preserves_history(self):
        run_c(self, r'''
#include <assert.h>
typedef short s16;
struct { int turnNo; } lbl_80265B70;
struct { int guardA, starGraph[52], guardB, coinGraph[52], star, coin; } lbl_80265750[4];
int saves;
int SLSaveFlagGet(void) { return 1; }
void GWSaveModeSet(int mode) { assert(0); }
void SLSaveBoardTurnExec(void) { ++saves; }
''' + function('REL/resultDll/player_results.c', 'fn_1_4694') + r'''
int main(void) {
    for (int i=0;i<4;++i) {
        lbl_80265750[i].coin=15+i;
        lbl_80265750[i].star=4+i;
    }
    fn_1_4694();
    lbl_80265B70.turnNo=1;
    fn_1_4694();
    assert(saves==2);
    for (int i=0;i<4;++i) {
        assert(!lbl_80265750[i].guardA && !lbl_80265750[i].guardB);
        assert(lbl_80265750[i].starGraph[0]==4+i && lbl_80265750[i].coinGraph[0]==15+i);
    }
}
''')
