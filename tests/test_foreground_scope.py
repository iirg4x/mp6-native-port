"""A Windows foreground hook must work without the developer draw counter."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]
GX = ROOT / 'third_party/aurora/lib'


class ForegroundScope(unittest.TestCase):
    def test_empty_and_submitted_draws(self):
        program = r'''
#include "gx/foreground_scope.hpp"
#include <cassert>
int main() {
    aurora::gx::fifo::ForegroundScope scope;
    assert(!scope.submitted());
    scope.note_draw(true, false);  // outside the hook
    assert(!scope.submitted());
    scope.set_active(true);
    scope.note_draw(false, false);
    scope.note_draw(true, true);   // compilation alone does not draw a list
    assert(!scope.submitted());
    scope.note_draw(true, false);
    scope.note_draw(false, false);
    assert(scope.submitted());
    scope.set_active(false);
    assert(!scope.submitted());
    scope.set_active(true);        // next camera, no stale draw
    assert(!scope.submitted());
    scope.note_draw(true, false);
    scope.set_active(true);        // a replacement scope starts empty
    assert(!scope.submitted());
}
'''
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as tmp:
            source = Path(tmp) / 'scope.cpp'
            source.write_text(program)
            exe = Path(tmp) / 'scope.exe'
            subprocess.run([build.ZIG, 'c++', '-std=c++17', '-O2', '-UNDEBUG', '-I', str(GX),
                            str(source), '-o', str(exe)], check=True, capture_output=True, timeout=120)
            subprocess.run([str(exe)], check=True, capture_output=True, timeout=15)

    def test_windows_foreground_uses_actual_geometry_submission(self):
        hook = (ROOT / 'include/mp6_ao_foliage_draw.h').read_text()
        self.assertNotIn('mp6_current_draw_index', hook)
        self.assertIn('const int submitted = GX2EndForegroundCapture();', hook)
        self.assertIn('if (submitted)', hook)
        for file, count in [('GXVert.cpp', 'nVerts'), ('GXDispList.cpp', 'nbytes'),
                            ('GXAurora.cpp', 'indexCount')]:
            source = (GX / 'dolphin/gx' / file).read_text()
            self.assertIn('#ifdef _WIN32\n  aurora::gx::fifo::foregroundScope.note_draw('
                          + count + ' != 0, __gx->inDispList != 0);\n#endif', source)
        aurora = (GX / 'dolphin/gx/GXAurora.cpp').read_text()
        end = aurora.split('int GX2EndForegroundCapture(void) {', 1)[1].split('}', 1)[0]
        self.assertLess(end.index('foregroundScope.submitted()'), end.index('GX2SetForegroundCapture(0)'))
