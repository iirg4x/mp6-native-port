"""Exercise route choice, spawning and intro logic in the patched minigames."""
import unittest

from tests.native_gameplay import function, function_body, run_c, source


HEADER = r"""
#include <assert.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
typedef int s32, BOOL;
typedef short s16;
typedef unsigned u32;
typedef struct { float x,y,z; } Vec, HuVecF;
typedef struct { void *data; } OMOBJ;
enum { FALSE, TRUE };
"""


class NativeMinigameEdges(unittest.TestCase):
    def test_only_empty_targets_strictly_within_reach(self):
        unit = source('REL/m642dll/main.c')
        pick = function_body(unit, 'fn_1_1660')
        empty = function_body(unit, 'fn_1_1BC8')
        run_c(self, HEADER + r"""
typedef struct { int flags,model; } M642GridCell;
typedef struct { M642GridCell *cell; float distance; s16 row,column; } M642Candidate;
static struct { int selection[2]; } game, *lbl_1_bss_2C = &game;
static void fn_800267CC(int model, Vec *p) { *p = (Vec){model,5300,0}; }
static int frandmod(int count) { return count - 1; }
static struct { M642GridCell *grid[2][9][9]; } board, *lbl_1_bss_18 = &board;
""" + pick + '\n' + empty + r"""
int main(void) {
    M642GridCell occupied = {0}, cleared = {4};
    Vec p = {0,5300,0}, out = {8,9,10};
    for (int team = 0; team < 2; team++)
    for (int row = 0; row < 9; row++)
    for (int col = 0; col < 9; col++) {
        M642GridCell **slot = &board.grid[team][row][col];
        int x = -400 + col*100, y = 5300 - row*200;
        p = (Vec){x,y,5};
        *slot = &occupied;
        out = (Vec){8,9,10};
        assert(!fn_1_1BC8(team, &p, &out));
        assert(out.x == 8 && out.y == 9 && out.z == 10);
        assert(fn_1_1BC8(1-team, &p, &out));
        *slot = &cleared;
        assert(fn_1_1BC8(team, &p, &out));
        *slot = NULL;
        for (int dx = -41; dx <= 41; dx++)
        for (int dy = -41; dy <= 41; dy++) {
            p = (Vec){x+dx,y+dy,5};
            int got = fn_1_1BC8(team, &p, &out);
            assert(got == (dx*dx + dy*dy < 40*40));
            if (got) assert(out.x == x && out.y == y && out.z == 0);
        }
    }
    p = (Vec){0,5300,0};
    assert(!fn_1_1BC8(-1, &p, &out) && !fn_1_1BC8(2, &p, &out));
    assert(!fn_1_1BC8(0, NULL, &out) && !fn_1_1BC8(0, &p, NULL));
    board.grid[0][0][2] = &occupied;
    board.grid[0][0][8] = &cleared;
    occupied.model = -200;
    assert(fn_1_1660(0, &p, &out, 2) && out.x == -300 && out.y == 5500);
    assert(!fn_1_1660(0, &p, &out, 2));
    assert(fn_1_1660(0, &p, &out, 0) && out.x == -200);
    assert(!fn_1_1660(2, &p, &out, 0));
    p.y = NAN;
    assert(!fn_1_1660(0, &p, &out, 0));
    assert(!fn_1_1BC8(0, &p, &out));
    p.y = INFINITY;
    assert(!fn_1_1BC8(0, &p, &out));
    return 0;
}
""")

    def test_all_seven_lane_layouts_and_difficulties(self):
        unit = source('REL/m659Dll/com.c')
        plan = function_body(unit, 'fn_1_5E9C')
        follow = function_body(unit, 'fn_1_64B0')
        run_c(self, HEADER + r"""
typedef struct { HuVecF position; double distance; int column,delay; } M659ComRoute;
typedef struct { int isCom,difficulty,routeIndex; M659ComRoute routes[22]; } M659ComRecord;
typedef struct { int state,column; } M659Motion;
typedef struct { M659ComRecord com; M659Motion motion; struct { int side; } info; } M659Player;
typedef struct { OMOBJ *obj; int countdown; } M659ComSlot;
typedef struct { M659ComSlot *players[4]; } M659ComManager;
typedef struct { Vec position; } Obstacle;
typedef struct { Obstacle *slots[7]; } M659OMRow;
static M659ComManager manager;
static OMOBJ mgr = {&manager}, *lbl_1_bss_60 = &mgr;
static s16 row, direction = -1;
static s16 fn_1_33B0(void) { return row; }
static void fn_1_6714(M659ComSlot *slot, s16 d) { direction = d; }
typedef struct { M659OMRow rows[22]; } M659OMData;
static M659OMData course;
static OMOBJ field = {&course}, *lbl_1_bss_4C = &field;
static int lbl_1_data_1D8[] = {5,3,2,2};
static float lbl_1_data_70[] = {-600,-400,-200,0,200,400,600};
static unsigned seed;
static int rand8(void) { return (seed = seed*1664525u + 1013904223u) >> 24; }
static double fn_1_4ABC(HuVecF a, HuVecF b) { return hypot(a.x-b.x,a.z-b.z); }
""" + plan + '\n' + follow + r"""
int main(void) {
    M659Player player = {0};
    OMOBJ obj = {&player};
    M659ComSlot slot = {&obj};
    Obstacle rock = {{0,0,5}};
    manager.players[0] = &slot;
    fn_1_5E9C(&slot);
    assert(seed == 0 && player.com.routes[0].distance == 0);
    player.com.isCom = 1;
    for (int difficulty = 0; difficulty < 4; difficulty++)
    for (int mask = 0; mask < 128; mask++) {
        player.com.difficulty = difficulty;
        for (int r = 0; r < 22; r++) {
            int closed = (mask + r*37) & 127;
            for (int lane = 0; lane < 7; lane++)
                course.rows[r].slots[lane] = closed & (1 << lane) ? &rock : NULL;
        }
        fn_1_5E9C(&slot);
        int previous = 3;
        for (int r = 0; r < 22; r++) {
            M659ComRoute plan = player.com.routes[r];
            int closed = (mask + r*37) & 127;
            assert(plan.column >= 0 && plan.column < 7);
            if (closed == 127) {
                assert(plan.column == previous && plan.delay == 1);
            } else {
                assert(!(closed & (1 << plan.column)));
            }
            assert(plan.position.x == lbl_1_data_70[plan.column]);
            assert(plan.position.z == 9000 + 3050*r);
            assert(plan.distance >= 3050 && plan.distance < 4000);
            assert(plan.delay >= 0 && plan.delay <= 10);
            previous = plan.column;
        }
    }
    row = 21;
    player.motion.column = 5;
    player.com.routes[21].column = 6;
    player.com.routes[21].delay = 1;
    course.rows[20].slots[6] = &rock;
    fn_1_64B0(&slot);
    assert(slot.countdown == 0 && player.com.routeIndex == 21);
    fn_1_64B0(&slot);
    assert(direction == -1);
    rock.position.z = -1;
    fn_1_64B0(&slot);
    assert(direction == 1);
    slot.countdown = 17;
    direction = -1;
    for (row = -1; row <= 22; row += 23) {
        fn_1_64B0(&slot);
        assert(direction == -1 && slot.countdown == 17 && player.com.routeIndex == 21);
    }
    return 0;
}
""")

    def test_intro_jumps_with_missing_and_live_props(self):
        unit = source('REL/m674Dll/targets.c')
        lookup = function_body(unit, 'fn_1_8EF8')
        intro = function_body(unit[unit.index('s32 fn_1_C2E8(M674PropWork *work)\n{'):],
                              'fn_1_C2E8')
        run_c(self, HEADER + r"""
typedef struct { int type; } Param;
typedef struct {
    Param *param;
    int id;
    Vec startPosition;
    struct {
        Vec position,rotation,targetPosition;
        int phase,timer,turnState,motionActive,shadowEnabled;
        float targetAngle;
    } state;
} M674PropWork;
static OMOBJ *lbl_1_bss_4BC[128];
static int lbl_1_bss_4AC, lbl_1_bss_4B0 = 1, stage, complete;
static Vec lbl_1_data_60C = {7,8,9};
static int fn_1_D5DC(M674PropWork *work, float rate, float height, int jump) {
    stage = jump; return complete;
}
static int fn_1_D020(M674PropWork *work, float speed) { return 1; }
static void fn_1_67CC(void *state, int index, float weight) {}
static int fn_80071A8C(void) { return 5; }
""" + lookup + '\n' + intro + r"""
int main(void) {
    Param param = {4};
    M674PropWork prop = {.param=&param}, missing = {0};
    prop.state.position = (Vec){21,22,23};
    OMOBJ empty = {NULL}, unloaded = {&missing}, loaded = {&prop};
    lbl_1_bss_4BC[0] = &empty;
    lbl_1_bss_4BC[1] = &unloaded;
    for (int present = 0; present <= 1; present++) {
        if (present) lbl_1_bss_4BC[127] = &loaded;
        M674PropWork actor = {.startPosition={1,2,3}};
        stage = complete = 0;
        for (int i = 0; i < 6; i++) assert(!fn_1_C2E8(&actor));
        if (present) {
            assert(actor.state.phase == 2 && stage == 3);
            assert(actor.state.targetPosition.x == 21 && actor.state.targetPosition.y == 122);
            assert(prop.state.position.y == 22);
        } else {
            assert(actor.state.phase == 3 && stage == 0);
            assert(!fn_1_C2E8(&actor) && stage == 18);
            assert(actor.state.targetPosition.y == 2);
        }
        complete = 1;
        assert(!fn_1_C2E8(&actor) && stage == 18 && actor.state.phase == 5);
        assert(actor.state.targetPosition.x == 1 && actor.state.targetPosition.y == 2);
        actor.state.motionActive = 0;
        assert(fn_1_C2E8(&actor) && actor.state.shadowEnabled);
    }
    return 0;
}
""")

    def test_spawn_retries_without_accessing_the_endpoint_or_stalling(self):
        run_c(self, HEADER + r"""
typedef struct { struct { struct { Vec pos; } base; } mesh; } HSF_OBJECT;
typedef struct { int timer,spawnPointNo,targetNo,model,firstStackF; Vec position; } M621Target;
static M621Target active[3], *lbl_1_bss_40[3] = {active,active+1,active+2};
static int draws, lookups, ready, mode, lbl_1_bss_3A;
static int lbl_1_data_258[21] = {[20]=20};
static HSF_OBJECT model;
static int fn_80071A8C(void) { return 5; }
static int fn_80071B58(void) { return 600; }
static void fn_1_390C(OMOBJ *obj) {}
static void fn_1_140(OMOBJ *obj, void (*next)(OMOBJ *)) { assert(next == fn_1_390C); ready++; }
static float frandf(void) { assert(++draws < 100); return mode == 0 || draws == 1 ? 1 : 0.99f; }
static HSF_OBJECT *fn_80026BF4(int unused, int n) {
    assert(n == 20); lookups++; return mode == 1 ? NULL : &model;
}
static void PSVECSubtract(Vec *a, Vec *b, Vec *out) {
    *out = (Vec){a->x-b->x,a->y-b->y,a->z-b->z};
}
static float PSVECSquareMag(Vec *v) { return v->x*v->x + v->y*v->y + v->z*v->z; }
#define fn_80026790(...)
#define fn_80026A44(...)
#define fn_8002D414(...)
#define fn_80026B8C(...)
#define fn_8006A030(...)
static struct { int vibrationDelay; } *lbl_1_bss_10[4];
""" + function('REL/m621dll/gameplay.c', 'fn_1_3678') + r"""
int main(void) {
    OMOBJ obj = {active};
    active[0].timer = 30;
    active[1].targetNo = 1;
    active[2].targetNo = 2;
    active[2].spawnPointNo = -1;
    for (mode = 0; mode < 3; mode++) {
        draws = lookups = 0;
        fn_1_3678(&obj);
        assert(!ready && active[0].spawnPointNo == -1 && active[0].timer == 30);
        assert(lookups == (mode ? 1 : 0));
    }
    model.mesh.base.pos.x = 300;
    draws = lookups = 0;
    fn_1_3678(&obj);
    assert(ready == 1 && draws == 2 && lookups == 1);
    assert(active[0].spawnPointNo == 20 && active[0].position.x == 300);
    return 0;
}
""")

    def test_contact_callbacks_check_indices_before_reading_the_player(self):
        run_c(self, HEADER + r"""
typedef Vec Point3d;
typedef float f32;
typedef double f64;
typedef struct { int paramB; } COL_NARROW_PARAM;
typedef struct { int actor; } Player;
static struct { Player *player; int motionSelection,unk24_3,unk24_4; float targetAngle,pushAngle; }
    lbl_1_bss_8[4];
static struct { int actor,secondaryActor; } lbl_1_bss_604[6][8];
static int reactions;
static void fn_80086BC8(int actor, Point3d *p) { *p = (Vec){actor,0,0}; }
static void fn_1_40F8(int player, int code) { assert(player == 3 && code == 3); reactions++; }
static void fn_80086CA8(int actor, float angle) {}
static float PSVECDotProduct(Vec *a, Vec *b) { return a->x*b->x + a->y*b->y + a->z*b->z; }
""" + function('REL/m666dll/scene.c', 'fn_1_4378') + r"""
int main(void) {
    Player p = {1};
    lbl_1_bss_8[3].player = &p;
    COL_NARROW_PARAM first = {-1}, second = {99};
    fn_1_4378(NULL, &second);
    fn_1_4378(&first, &second);
    first.paramB = 4;
    fn_1_4378(&first, &second);
    assert(!reactions);
    first.paramB = 3;
    fn_1_4378(&first, NULL);
    fn_1_4378(&first, &second);
    assert(reactions == 1);
    second.paramB = -1;
    fn_1_4378(&first, &second);
    assert(!lbl_1_bss_8[3].unk24_3);
    second.paramB = 51;
    fn_1_4378(&first, &second);
    assert(lbl_1_bss_8[3].unk24_3 && lbl_1_bss_8[3].targetAngle == 30);
    return 0;
}
""")

    def test_final_light_first_sweep_and_tied_scores(self):
        lights = source('REL/m617dll/result.c')
        start = lights.index('for (lightIndex = 0;')
        sweep = function('REL/m627dll/gameplay.c', 'fn_1_9A2C')
        ranks = function('REL/optionDll/records.c', 'fn_1_8CA4')
        run_c(self, HEADER + r"""
static struct Light { int modelId,localLightPoolId; } lbl_1_bss_E88[96], sourceLight = {-1,7};
static int seen;
static void fn_1_3CD0(int model, int local) { assert(model == seen++ && local == 7); }
static struct { struct { int finalScore, character; } decaRecord[4]; } lbl_1_bss_8 =
    {{{500,0},{500,1},{412,2},{412,-1}}};
static int rank(s16 recordIndex) {
    s16 j, previousScore, rankIndex;
""" + ranks[ranks.index('j = rankIndex = 0;'):ranks.index('HuSprBankSet(lbl_1_bss_5D4, 69, rankIndex)')] + r"""
    return rankIndex;
}
int main(void) {
    struct Light *light = &sourceLight;
    int lightIndex;
    for (int i=0; i<96; i++) lbl_1_bss_E88[i].modelId = i;
""" + lights[start:lights.index('light = &lbl_1_bss_458[0];', start)].rstrip().removesuffix('}') + r"""
    assert(seen == 96);
    Vec sweepDirection = {9,8,7};
""" + sweep[sweep.index('sweepDirection.x ='):sweep.index('switch (fn_1_7B98')] + r"""
    assert(sweepDirection.x == -1 && sweepDirection.y == 0 && sweepDirection.z == 0);
    assert(rank(0) == 0 && rank(1) == 0 && rank(2) == 2 && rank(3) == 3);
    return 0;
}
""")
