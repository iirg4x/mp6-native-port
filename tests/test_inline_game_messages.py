"""Text passed by address must stay live and bypass the 32-bit archive-ID API."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import apply_patches, build
from tests.test_native_modes import function_body

ROOT = Path(__file__).resolve().parents[1]


def source(rel):
    return apply_patches.generated_source(apply_patches.require_pinned_decomp(), 'src/' + rel)


class InlineGameMessages(unittest.TestCase):
    def test_native_call_sites(self):
        counts = {'capevent': 1, 'capspecial': 8, 'capthrow': 1, 'mgcall': 1, 'dice': 1}
        for name, expected in counts.items():
            with self.subTest(board=name):
                src = source('board/' + name + '.c')
                self.assertEqual(src.count('mp6_board_window_top_insert_text('), expected)
                self.assertNotRegex(src, r'mbWinTopInsertMesSet\(\s*(?:\(u32\)|MESSNUM_PTR)')
        for rel, expected in (
            ('fileseldll/filesel', 4), ('fileseldll/saveload', 3),
            ('mgmfreedll/menu', 2), ('mgmrenshodll/messages', 2)
        ):
            with self.subTest(window=rel):
                src = source('REL/' + rel + '.c')
                self.assertEqual(src.count('mp6_window_insert_text('), expected)
                self.assertNotRegex(src, r'HuWinInsertMesSet\([^,]+,\s*(?:\(u32\)|MESSNUM_PTR)')
        repair = source('REL/fileseldll/saveload.c')
        self.assertIn('static const char boxNumbers', repair)
        self.assertEqual(repair.count('boxNumbers[i]'), 3)
        name = source('REL/fileseldll/filename.c')
        self.assertEqual(name.count('mp6_window_set_text(nameWinId, nameMes)'), 4)
        mic = source('game/mic.c')
        self.assertIn('mp6_window_measure_text((const char *)MCSelWinWork.item', mic)
        self.assertIn('mp6_window_set_text(MCSelWinWork.winId, (const char *)MCSelWinWork.item)', mic)

    def test_native_and_archive_sizes_share_metrics_and_reset_state(self):
        game = source('game/window.c')
        streak = source('REL/mgmrenshodll/messages.c')
        defs = '\n'.join(function_body(game, name) for name in [
            'mp6_window_measure_bytes', 'GetMesMaxSizeSub', 'mp6_window_finish_size',
            'mp6_window_measure_text', 'mp6_window_measure_insert_text',
            'HuWinMesMaxSizeGet', 'HuWinMesMaxSizeBetGet',
        ])
        slots = '\n'.join(function_body(streak, name) for name in ('fn_1_1250', 'fn_1_12A8'))
        code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
typedef int BOOL;
typedef int32_t s32;
typedef unsigned char u8;
typedef int16_t s16;
typedef uint32_t u32;
typedef struct {float x,y;} HuVec2f;
enum {TRUE=1, FALSE=0, HUWIN_INSERTMES_MAX=8, WIN_TILE_DIMENSION_MASK=65520,
      MP6_MESSNUM_ENCODED_MAX=0x01000000};
static int lookups, winInsertF, cancelCRF, winTabSize = 24;
static s16 winMaxWidth, winMaxHeight;
static uint16_t mesHInsert[8], mesWInsert[8];
static unsigned char fontWidthP[256];
static struct {int glyphWidth;} spcFontTbl[32];
static const char *inserted[8];
static s32 lbl_1_data_10[8] = {0,1,2,3,4,5,6,7};
static void mp6_window_insert_text(s16 win, const char *p, s16 n) {
    assert(win == 42 && n >= 0 && n < 8);
    inserted[n] = p;
}
static char *HuWinMesPtrGet(u32 id) {
    ++lookups;
    if (id == 0x10001) return "A\nBB";
    if (id == 0x10002) return "A\x1f\x01";
    return NULL;
}
''' + defs + '\n' + slots + r'''
int main(void) {
    HuVec2f a, b;
    char local[] = "A\nBB";
    memset(fontWidthP, 7, sizeof(fontWidthP));
    fontWidthP[0xC3] = 12;
    fn_1_12A8(42);
    for (int i = 0; i < 8; i++) {
        assert(inserted[i] && inserted[i][0] == 0);
        mp6_window_measure_insert_text(inserted[i], i);
        assert(mesWInsert[i] == 0);
    }
    mp6_window_measure_text(local, &a);
    assert(!lookups && a.x == 32 && a.y == 68);
    HuWinMesMaxSizeGet(1, &b, 0x10001u);
    assert(lookups == 1 && b.x == a.x && b.y == a.y);
    mp6_window_measure_insert_text("A\xC3", 0);
    assert(mesWInsert[0] == 21);
    mp6_window_measure_text("A\x1f\x01", &a);
    assert(lookups == 1 && a.x == 48 && a.y == 42 && !mesWInsert[0]);
    mp6_window_measure_insert_text("A\xC3", 0);
    HuWinMesMaxSizeBetGet(&b, 0x10002u, 0x10002u);
    assert(lookups == 2 && a.x == b.x && a.y == b.y && !mesWInsert[0]);
    winTabSize = 16;
    cancelCRF = TRUE;
    mp6_window_measure_text("A\nBB", &a);
    assert(a.y == 42 && !cancelCRF && winTabSize == 24);
    HuWinMesMaxSizeGet(1, &a, 0x12345u);
    assert(lookups == 3 && a.x == 16 && a.y == 16);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as folder:
            path, exe = Path(folder) / 'text.c', Path(folder) / 'text.exe'
            path.write_text(code, encoding='utf8')
            result = subprocess.run(
                [build.ZIG, 'cc', '-O2', '-UNDEBUG', '-fsigned-char', '-Werror=pointer-to-int-cast',
                 '-std=gnu11', str(path), '-o', str(exe)],
                capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
