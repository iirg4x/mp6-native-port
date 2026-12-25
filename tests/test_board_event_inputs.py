"""Exercise the actual decision code with normal and missing board inputs."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tests.test_native_modes import function_body
from tools import apply_patches, build


ROOT = Path(__file__).resolve().parents[1]


def source(path):
    return apply_patches.generated_source(apply_patches.require_pinned_decomp(), 'src/' + path)


class BoardEventInputs(unittest.TestCase):
    def test_roll_opponent_and_paired_destinations(self):
        duel = function_body(source('board/capevent.c'), 'mbev_CapPlayerComSelKettouGet')
        cap = source('board/capthrow.c')
        roll = function_body(cap, 'mbev_CapKuribo')
        roll = roll[roll.index('/* Choose a weighted'):]
        roll = roll[:roll.index('HuPrcSleep(30);')]
        table = cap[cap.index('static int kuriboCoinTbl'):].split(';', 1)[0] + ';'
        route = function_body(source('REL/w06Dll/board_main.c'), 'fn_1_1FCC')
        route = route[:route.index('if (MBTimeDayGet())')]

        # Stop at the boundary where the game would start showing prices.
        # None of the missing-route cases may start the transaction.
        code = r'''
#include <assert.h>
#include <stddef.h>
#include <limits.h>
#include <stdint.h>
typedef int16_t s16;
typedef int32_t s32;
typedef uint32_t u32;
typedef float f32;
typedef int MASU, HuVec2f, Point3d;
enum { TRUE=1, MASU_NULL=-1, MASU_LINK_MAX=5, CAPTHROW_RANDOM_RANGE=100,
       CAPTHROW_DICE_TYPE_KURIBO=13 };
static int randomRoll, die, requested, rolls, opponent;
static signed char diceKuriboNumTbl[5] = {0, 1, 2, 3, -1};
static int mbRandMod(int n) { return randomRoll; }
static int mbDiceExec(int player, int type, signed char *table, int face,
                      int pad, int wait, void *pos, int color) {
    assert(player == 2 && type == 13 && table == diceKuriboNumTbl && pad && wait);
    assert(!pos && color == 0);
    requested = face;
    ++rolls;
    return die;
}
static int mbev_CapPlayerComSelRandomGet(int p, int s, int *list, int n) { return opponent; }
''' + duel + '\n' + table + r'''
static int payout(void) {
    int payerPlayerNo = 2, diceFaceOrCoinAmount;
''' + roll + r'''
    return diceFaceOrCoinAmount;
}
static const u32 lbl_1_data_84[6] = {1, 2, 4, 8, 16, 32};
static struct { struct { int dataId; } displayObjects[6]; } lbl_1_bss_404;
static int entrance, exitTile, parent, attr, picked, calls;
static u32 mask;
static MASU *mbMasuGet(s16 tile) { return NULL; }
static u32 mbMasuMAttrGet(s16 tile) {
    assert(tile >= 0);
    return tile == entrance ? attr : 0;
}
static s16 mbMasuTypeFindLink(s16 tile, int type) { return entrance; }
static s16 mbMasuFind_MAttrIdGet(int id, u32 m) {
    assert(id == MASU_NULL && m != 0);
    mask = m;
    return exitTile;
}
static s16 mbMasuLinkParentGet(s16 tile, s16 *links) {
    assert(tile != MASU_NULL && tile == exitTile);
    ++calls;
    if (!parent) return 0;
    links[0] = parent;
    return 1;
}
''' + route + r'''
        picked = landingSpace;
    }
}
static void check_route(int expected, int reads) {
    picked = -1;
    calls = 0;
    mask = 0;
    fn_1_1FCC(0, 1);
    assert(picked == expected && calls == reads);
}
int main(void) {
    int amounts[] = {3, 5, 10, 20, 30, 40};
    int faces[] = {0, 0, 1, 1, 1, 2, 2, 2, 3, 3};
    for (randomRoll = 0; randomRoll < 10; ++randomRoll) {
        for (die = -6; die <= 9; ++die) {
            rolls = 0;
            int actual = payout();
            assert(rolls == 1 && requested == faces[randomRoll]);
            assert(actual == (die >= 1 && die <= 6 ? amounts[die-1] : 0));
        }
    }
    die = INT_MIN; assert(!payout());
    die = INT_MAX; assert(!payout());

    int list[] = {-1, 3, 2};
    opponent = 3; assert(mbev_CapPlayerComSelKettouGet(1, 0, list, 3) == 0);
    opponent = 2; assert(mbev_CapPlayerComSelKettouGet(1, 0, list, 3) == 1);
    opponent = 1; assert(mbev_CapPlayerComSelKettouGet(1, 0, list, 3) == -1);
    opponent = -1;
    assert(mbev_CapPlayerComSelKettouGet(1, 1, NULL, 0) == -1);
    assert(mbev_CapPlayerComSelKettouGet(1, 1, list, 1) == -1);

    entrance = -1; check_route(-1, 0);
    entrance = 2; attr = 0; check_route(-1, 0);
    for (int i = 0; i < 6; ++i) {
        attr = lbl_1_data_84[i];
        for (int j = 0; j < 6; ++j) {
            if (j == i) continue;
            for (int k = 0; k < 6; ++k) lbl_1_bss_404.displayObjects[k].dataId = 4;
            check_route(-1, 0);
            lbl_1_bss_404.displayObjects[i].dataId = 2;
            check_route(-1, 0);
            lbl_1_bss_404.displayObjects[j].dataId = 2;
            exitTile = -1; check_route(-1, 0);
            exitTile = j + 10; parent = 0; check_route(-1, 1);
            parent = j + 20; check_route(parent, 1);
            assert(mask == lbl_1_data_84[j]);
        }
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as temp:
            path, exe = Path(temp) / 'events.c', Path(temp) / 'events.exe'
            path.write_text(code, encoding='utf8')
            result = subprocess.run(
                [build.ZIG, 'cc', '-O2', '-UNDEBUG', '-Werror=unsequenced',
                 '-Werror=sometimes-uninitialized', '-std=gnu11', str(path), '-o', str(exe)],
                capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
