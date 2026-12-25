"""Keep native draws on the same FIFO and preserve each original vertex."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from tools import apply_patches, build

ROOT = Path(__file__).resolve().parents[1]
SOURCE = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"', re.S)
BOUNDARIES = re.compile(
    r'\b(GXBeginDisplayList|GXEndDisplayList|GXBegin|GXEnd|DrawParticleQuad)\s*\(')


class NativeDrawBoundaries(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.decomp = Path(apply_patches.require_pinned_decomp())

    def test_overlay_draws_close_before_switching_lists(self):
        # DrawParticleQuad starts a draw in a shared header. Each caller closes it.
        for path in sorted((self.decomp / 'src/REL').rglob('*')):
            if path.suffix not in ('.c', '.cpp'):
                continue
            relative = path.relative_to(self.decomp).as_posix()
            original = path.read_text(encoding='utf-8', errors='surrogateescape')
            patch = Path(apply_patches.patch_file(relative))
            changes = patch.read_text(encoding='utf-8', errors='surrogateescape') if patch.exists() else ''
            if not any(name in original or name in changes for name in
                       ('GXBegin', 'GXWGFifo', 'DrawParticleQuad')):
                continue
            with self.subTest(source=relative):
                text = apply_patches.apply_unified_diff(original, changes, relative)
                text = SOURCE.sub('', text)
                self.assertNotRegex(text, r'\bGXWGFifo\s*\.')
                drawing = recording = False
                for token in BOUNDARIES.findall(text):
                    if token in ('GXBegin', 'DrawParticleQuad'):
                        self.assertFalse(drawing, 'starting a second draw before GXEnd')
                        drawing = True
                    elif token == 'GXEnd':
                        # Outside lists a shared draw can finish in either branch
                        # of a conditional, or call a local setup helper.
                        if recording:
                            self.assertTrue(drawing, 'stray GXEnd in a display list')
                        drawing = False
                    else:
                        self.assertFalse(drawing, 'changing FIFO during a draw')
                        self.assertEqual(recording, token == 'GXEndDisplayList')
                        recording = not recording
                self.assertFalse(drawing, 'missing GXEnd')
                self.assertFalse(recording, 'unfinished display list')

    def test_filter_vertex_order_matches_console_writes(self):
        relative = 'src/REL/safdll/saf.c'
        original = (self.decomp / relative).read_text(encoding='utf-8')
        native = apply_patches.generated_source(self.decomp, relative)
        fields = re.compile(r'GXWGFifo\.f32 = (.*?);|GX(?:Position3f32|TexCoord2f32)\((.*?)\);')

        def vertex_stream(text):
            return [value.strip() for store, args in fields.findall(text)
                    for value in (store or args).split(',')]

        self.assertEqual(native.count('GXWGFifo'), 0)
        self.assertEqual(vertex_stream(original), vertex_stream(native))
        batches = re.findall(r'GXBegin\(GX_QUADS, GX_VTXFMT0, (\d+)U?\);(.*?)GXEnd\(\);',
                             native, flags=re.S)
        self.assertEqual(len(batches), 8)
        for count, draw in batches:
            self.assertEqual(int(count), draw.count('GXPosition3f32('))
            self.assertEqual(int(count), draw.count('GXTexCoord2f32('))

    def test_battle_payout_quads_and_recorder_capacity(self):
        source = apply_patches.generated_source(self.decomp, 'src/REL/resultDll/particle_renderer.c')
        start = source.index('    }\n', source.index('coords[3].y =', source.index('s16 fn_1_AD24('))) + 6
        end = source.index('    return modelId;', start)
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            (directory / 'record.inc').write_text(source[start:end], encoding='utf-8')
            executable = directory / 'payout.exe'
            result = subprocess.run([
                build.ZIG, 'cc', '-std=c11', '-I', str(directory), '-O1', '-UNDEBUG',
                str(ROOT / 'tests/native/battle_payout_selftest.c'), '-o', str(executable),
            ], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
