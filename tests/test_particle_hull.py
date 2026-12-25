"""Tight particle shapes (include/mp6_particle_hull.h): the polygon code against
brute force, and the wiring that keeps the pictures the same."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]
HULL = ROOT/'src/hsf/mp6_particle_hull.c'
FIXTURE = ROOT/'tests/native/particle_hull_selftest.c'
PATCH = ROOT/'compat/decomp/src__game__hsfanim.c.patch'


class ParticleHull(unittest.TestCase):
    def test_polygon_holds_every_visible_sample(self):
        with tempfile.TemporaryDirectory(prefix='phull-', dir=ROOT/'build') as tmp:
            exe = Path(tmp)/'phull.exe'
            result = subprocess.run([build.ZIG, 'cc', '-O1', '-DMP6_PARTICLE_HULL_COMPUTE_ONLY',
                                     '-I'+str(ROOT/'include'), str(FIXTURE), str(HULL), '-o', str(exe)],
                                    capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            self.assertIn('particle hull: ok', result.stdout)

    def test_pool_draw_falls_back_to_squares(self):
        source = HULL.read_text()
        begin = source[source.index('const void *mp6_particle_hull_begin'):]
        begin = begin[:begin.index('\n}\n')]
        # Animated pools pick a sub-image through the texture matrix.
        self.assertIn('particle->attr & (1 << 3)', begin)
        # A pool is only drawn from the polygon built for it and its bitmap.
        for field in ('pool->dlOwner != particle->dlBuf', 'pool->maxCnt != particle->maxCnt',
                      'pool->anim != particle->anim', 'pool->bmpData != bmp->data'):
            self.assertIn(field, begin)
        # Generated mips (anisotropic filtering) spread alpha past level 0.
        self.assertIn('may_get_mips(', begin)
        self.assertIn('MP6_PARTICLE_HULL', source)

    def test_hsfanim_wiring(self):
        patch = PATCH.read_text()
        self.assertIn('+    mp6_particle_hull_create(particle);', patch)
        self.assertIn('hullDl = mp6_particle_hull_begin(particleP, &hullDlSize);', patch)
        self.assertIn('if (hullDl != NULL) GXCallDisplayList((void *)hullDl, hullDlSize); else', patch)
        launcher = (ROOT/'src/gx/ui/launcher_core.cpp').read_text()
        self.assertIn('mp6_particle_hull_note_anisotropy(', launcher)

    def test_savestate_carve_out(self):
        self.assertIn('"src/hsf/mp6_particle_hull.c"', (ROOT/'tools/build.py').read_text())
        self.assertIn('#include "mp6_host_section.h"', HULL.read_text())


if __name__ == '__main__':
    unittest.main()
