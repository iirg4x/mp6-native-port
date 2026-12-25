"""Per-tick costs of a board at high Quick Party speeds.

The seal of every tick (mp6_fi_note_frame_end -> fi_def_seal) compared every
float of every CPU-skinned buffer with the previous tick's, one float and one
branch at a time: the largest part of the seal on Towering Treetop. It now
asks fi_def_motion, which gives the same answer with comparisons the compiler
does several floats at a time.

Material records (third_party/aurora/lib/gx/material.cpp) end every material
block: the block's entries were sorted with std::sort and copied into a newly
allocated list each time, though most blocks match a record made earlier.
They are now put in order with an insertion sort (only rewritten entries
move) into a list that keeps its storage."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build
from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


def read(path):
    return Path(path).read_text(encoding='utf-8')


class SealMotion(unittest.TestCase):
    def test_find_moving_uses_the_vector_friendly_motion_test(self):
        fi = read(ROOT / 'src/gx/frame_interp.c')
        find = function(fi, 'fi_def_find_moving')
        self.assertIn('fi_def_motion(cur->arena + b->offset, prev->arena + p->offset, b->floats) != 1', find)
        self.assertNotIn('maxMove', find)
        motion = function(fi, 'fi_def_motion')
        self.assertIn('moved |= d > 0.0f;', motion)
        self.assertIn('jumped |= d >= snap;', motion)

    def test_the_pair_is_compared_by_its_first_blend_not_the_seal(self):
        fi = read(ROOT / 'src/gx/frame_interp.c')
        seal = function(fi, 'fi_def_seal')
        self.assertNotIn('fi_def_find_moving', seal)
        self.assertIn('set->movingKnown = 0;', seal)
        blend = function(fi, 'fi_def_blend')
        find = blend.index('fi_def_find_moving(cur, prev);')
        self.assertLess(blend.index('if (s_defLatest < 0 || s_defPrev < 0 || alpha == 0.0) return 0;'), find)
        self.assertLess(find, blend.index('for (i = 0; i < cur->movingCount; ++i)'))
        self.assertIn('cur->movingKnown = 1;', blend)
        # The other readers of the moving list run only after a blend.
        self.assertIn('if (s_defBlended == 0 || s_defLatest < 0) return;', function(fi, 'fi_def_restore'))
        self.assertIn('if (!address || !s_defBlended) return NULL;', function(fi, 'fi_rt_deformed_array'))

    def test_motion_matches_the_largest_difference_rule(self):
        fi = read(ROOT / 'src/gx/frame_interp.c')
        start = fi.index('static int fi_def_motion(')
        body = fi[start:fi.index('\n}\n', start) + 3]
        with tempfile.TemporaryDirectory(prefix='fi-def-motion-', dir=ROOT / 'build') as tmp:
            directory = Path(tmp)
            (directory / 'fi_def_motion.inc').write_bytes(body.encode())
            exe = directory / 'test.exe'
            result = subprocess.run([build.ZIG, 'cc', '-target', 'x86_64-windows-gnu', '-O2', '-I' + str(directory),
                                     str(ROOT / 'tests/native/fi_def_motion_selftest.c'), '-o', str(exe)],
                                    capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


class MaterialRecordEnd(unittest.TestCase):
    def test_capture_end_sorts_in_place_and_allocates_only_on_miss(self):
        material = read(AURORA / 'lib/gx/material.cpp')
        end = function(material, 'capture_end')
        self.assertNotIn('std::sort', end)
        self.assertIn('for (; j > 0 && g_capture[j - 1].seq > moving.seq; --j) g_capture[j] = g_capture[j - 1];', end)
        # A hit now compares the captured entries directly. Even a reused
        # temporary vector would copy the entire block on every draw.
        lookup = end.index('hash_entries(g_capture, count)')
        hit = end.index('return handle;', lookup)
        miss = end.index('new Record')
        self.assertLess(hit, miss)
        self.assertIn('same(g_records[', end[lookup:hit])
        self.assertIn('->entries, g_capture, count)', end[lookup:hit])
        self.assertNotIn('std::vector<Entry>', end)
        self.assertNotIn('.reserve(', end[:miss])
        self.assertIn('rec->entries.reserve(count);', end[miss:])
        self.assertIn('rec->entries.push_back(g_capture[i].entry);', end[miss:])


if __name__ == '__main__':
    unittest.main()
