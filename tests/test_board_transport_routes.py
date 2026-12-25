"""Run transport decisions up to the first animation with complete and missing links."""
import unittest

from tests.native_gameplay import function, run_c


class BoardTransportRoutes(unittest.TestCase):
    def test_routes_and_course_boundaries(self):
        pair = function('REL/s02Dll/s02.c', 'fn_1_1120')
        ride = function('REL/w03Dll/board.c', 'fn_1_C59C')
        raft = function('REL/w05Dll/board.c', 'fn_1_9528')
        arc = function('REL/w05Dll/board.c', 'fn_1_CE08')
        course = function('REL/mgmrenshodll/course.c', 'fn_1_4ADC')
        run_c(self, r'''
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
typedef int16_t s16;
typedef int32_t s32;
typedef uint32_t u32;
typedef float f32;
typedef int ANIMDATA, MBCAMERA, Mtx, HU3D_MODELID, OMOBJ, W05_BOARD_WORK, GXColor, S02PairModelIds;
typedef struct { float x, y, z; } HuVecF, Point3d;
enum { MASU_NULL=-1 };
static struct { int mdlId[18]; } scenery, *lbl_1_bss_FC = &scenery;
static int MgModePlayNum;
static void fn_800267CC(int model, Point3d *p) { p->z = model; }
''' + course + r'''
static W05_BOARD_WORK *lbl_1_bss_8;
static const int lbl_1_data_24C[] = {2, 8};
static struct { int pair[2]; } s02Work = {{31, 43}};
static int attrs, first, second, dest, selected, reads, lookups, zooms;
static u32 expected;
static MBCAMERA *mbCameraGet(void) { return NULL; }
static int mbMasuMAttrGet(s16 space) { assert(space == 1); return attrs; }
static int mbMasuAttrFindLink(s16 space, u32 flags) {
    assert(flags == (1 << 13) && (space == 1 || space == first));
    return space == 1 ? first : second;
}
static int mbMasuFind_MAttrIdGet(s16 start, u32 mask) {
    assert(start == MASU_NULL && mask == expected);
    ++lookups;
    return dest;
}
static void mbMasuPosGet(int id, HuVecF *pos) {
    assert(id > 0 && id <= 4);
    *pos = (HuVecF){id,0,0};
    ++reads;
}
static float mbCameraZoomGet(void) { ++zooms; return 1; }
''' + pair[:pair.index('for (i = 0; i < 3; i++)')] + r'''
    assert(targetMasu == dest);
    selected = pairObj;
}
''' + ride[:ride.index('particleAnimation = HuSprAnimRead')] + r'''
    assert(exitPosition.x == dest);
    selected = route;
}
''' + raft[:raft.index('mbCameraPlayerViewSet(')] + r'''
    assert(spacePosition.x == 1 && linkedPosition.x == first && launchPosition.x == second);
    assert(destinationPosition.x == dest && destination.x == dest);
    selected = targetSpace;
}
''' + arc[:arc.index('mbPlayerPosGet(')] + r'''
    assert(destination.x == dest);
    selected = destinationSpace;
}
static void reset(u32 mask, int exit) {
    expected = mask;
    selected = -1;
    reads = lookups = zooms = 0;
    dest = exit;
}
int main(void) {
    int sections[10] = {1,2,3,4,5,8,10,13,16,17};
    for (int i=0; i<18; ++i) scenery.mdlId[i] = i;
    for (MgModePlayNum=-1; MgModePlayNum <= 102; ++MgModePlayNum) {
        int i = MgModePlayNum <= 0 ? 0 : MgModePlayNum > 100 ? 9 : (MgModePlayNum-1)/10;
        assert(fn_1_4ADC() == sections[i]);
    }
    for (attrs=0; attrs<64; ++attrs) {
        for (int valid=0; valid<2; ++valid) {
            int exit = valid ? 4 : -1;
            reset(attrs & 1 ? 2 : 8, exit);
            fn_1_1120(0,1);
            assert(lookups == !!(attrs & 5));
            assert(selected == ((valid && (attrs & 5)) ? ((attrs & 1) ? 31 : 43) : -1));
            reset(64, exit);
            fn_1_C59C(0,1);
            int moved = valid && (attrs & 40);
            assert(lookups == !!(attrs & 40) && reads == moved && zooms == moved);
            assert(selected == (moved ? ((attrs & 8) ? 0 : 1) : -1));
        }
    }
    for (int state=0; state<16; ++state) {
        reset(64, (state & 8) ? 4 : -1);
        first = (state & 2) ? 2 : -1;
        second = (state & 4) ? 3 : -1;
        fn_1_9528(0, (state & 1) ? 1 : -1);
        assert(lookups == ((state & 7) == 7));
        assert(reads == (state == 15 ? 5 : 0) && selected == (state == 15 ? 4 : -1));
        reset(1u << state, dest);
        fn_1_CE08(0,expected,90);
        assert(selected == dest && reads == (dest > 0));
    }
    reset(64,4);
    fn_1_1120(0,-1); fn_1_C59C(0,-1);
    assert(lookups == 0 && !reads && !zooms && selected == -1);
    return 0;
}
''')


if __name__ == '__main__':
    unittest.main()
