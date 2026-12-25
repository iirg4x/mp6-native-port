"""Player builds ship the layout of disc graphics, never their contents."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from tools import build
from setup.lib import nod_ffi


ROOT = Path(__file__).resolve().parents[1]
JAVA = ROOT / 'packaging/android/app/src/main/java/com/mp6/game'


def layout():
    definition = (ROOT / 'include/mp6_disc_art.def').read_text(encoding='utf-8')
    return [(part.lower(), name, int(offset, 16), int(size))
            for part, name, offset, size in re.findall(
                r'^MP6_ART\((DOL|REL), (\w+), (0x[\da-f]+), (\d+)\)$', definition, re.M)]


class DiscVisuals(unittest.TestCase):
    def test_importers_match_the_native_ranges(self):
        spans = []
        for part, _, offset, size in layout():
            if spans and spans[-1][0] == part and sum(spans[-1][1:]) == offset:
                spans[-1][2] += size
            else:
                spans.append([part, offset, size])
        self.assertEqual(len(layout()), 22)
        for part, end in (("dol", nod_ffi.DISC_DOL_MIN_BYTES), ("rel", nod_ffi.DISC_BOOT_REL_MIN_BYTES)):
            self.assertEqual(end, max(off + size for source, off, size in spans if source == part))
        self.assertEqual(sum(size for _, _, size in spans), 119528)
        for path in (JAVA / 'Mp6DiscVisuals.java', ROOT / 'packaging/web/js/disc-visuals.js'):
            with self.subTest(path=path):
                source = path.read_text(encoding='utf-8')
                self.assertIn('visuals-v1.bin', source)
                actual = re.findall(r'(?:(?:copy\()|\[)(dol|rel), (\d+), (\d+)', source)
                self.assertEqual([[p, int(o), int(n)] for p, o, n in actual], spans)

    def test_generated_graphics_are_off_the_compiler_search_path(self):
        for path in ('build.py', 'build_wasm.py'):
            self.assertNotIn('DECOMP_INC_DATA', (ROOT / 'tools' / path).read_text(encoding='utf-8'))
        for name in ('game__sreset', 'game__font', 'game__hsfman', 'game__fault', 'REL__bootDll__data'):
            patch = ROOT / 'compat/decomp' / f'src__{name}.c.patch'
            self.assertIn('+#include "mp6_disc_art.h"', patch.read_text(encoding='utf-8'))

    def test_disc_and_local_import_round_trip(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            (folder / 'sys').mkdir()
            (folder / 'files/dll').mkdir(parents=True)
            sources = {'dol': bytearray(2416640), 'rel': bytearray(94772)}
            expected = bytearray()
            for i, (part, _, offset, size) in enumerate(layout(), 1):
                data = bytes((i + j) % 251 for j in range(size))
                sources[part][offset:offset + size] = data
                expected.extend(data)
            (folder / 'sys/main.dol').write_bytes(sources['dol'])
            (folder / 'files/dll/bootDll.rel').write_bytes(sources['rel'])
            (folder / 'expected').write_bytes(expected)
            utility = folder / 'visuals.exe'
            subprocess.run([build.ZIG, 'cc', '-std=c11', '-O1', '-I', ROOT / 'include',
                            ROOT / 'src/dvd/disc_art.c', ROOT / 'tests/native/disc_art_selftest.c',
                            '-o', utility], check=True, cwd=folder)
            subprocess.run([utility], check=True, cwd=folder)


if __name__ == '__main__':
    unittest.main()
