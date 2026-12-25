"""Pit Boss (m671) widescreen: the terraces and deck aisles carry on into the margins."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


def added(rel):
    patch = (ROOT / 'compat/decomp' / rel.replace('/', '__')).read_text(encoding='utf-8')
    return '\n'.join(line[1:] for line in patch.splitlines() if line.startswith('+'))


def body(source, head):
    text = source[source.index(head):]
    return text[:text.index('\n}\n')]


class PitBossWidescreen(unittest.TestCase):
    def test_stair_blocks_mirror_across_their_outer_edges(self):
        text = added('src/REL/m671DLL/resources.cpp.patch')
        self.assertIn('#include "mp6_widescreen.h"', text)
        self.assertIn('short stage = motionAnimation->id();', text)
        # cube12/cube16 run outward toward local -Z, cube17/cube18 toward +Z.
        for name, side in (('cube12', -1), ('cube16', -1), ('cube17', 1), ('cube18', 1)):
            self.assertIn(f'mp6_widescreen_mirror_mesh_at_bound(stage, "{name}", 0, 2, {side});', text)

    def test_deck_aisles_continue_as_seamless_mirrored_tiles(self):
        text = added('src/REL/m671DLL/resources.cpp.patch')
        for name in ('obj4', 'obj10'):
            self.assertIn(f'mp6_widescreen_extend_mirror_tiled_rim(stage, "{name}", 0, 845.0f, 1200.0f, 0.5f);',
                          text)

    def test_strip_mirror_reverses_every_triangle(self):
        source = (ROOT / 'src/hsf/mp6_widescreen_extrude.c').read_text(encoding='utf-8')
        write = body(source, 'static void mp6_ws_mirror_strip_write_faces(')
        # GX emits index[0], index[2], index[1], data...; doubling the first
        # corner flips the parity of every following triangle.
        self.assertIn('tail[f].strip.index[0] = s0;', write)
        self.assertIn('tail[f].strip.index[2] = s0;', write)
        self.assertIn('tail[f].strip.index[1] = s1;', write)
        self.assertIn('tail[f].strip.count = n + 1;', write)
        self.assertIn('tail[f].index[1] = tail[f].index[2];', write)
        register = body(source, 'void mp6_widescreen_mirror_mesh_at_bound(')
        # The plane is the mesh's own outer bound, so copy and original meet.
        self.assertIn('plane = side < 0 ? fminf(plane, c) : fmaxf(plane, c);', register)
        self.assertIn('if (pool != NULL) HuMemDirectFree(pool);', register)

    def test_mirrored_tiles_start_mirrored_at_the_boundary(self):
        source = (ROOT / 'src/hsf/mp6_widescreen_extrude.c').read_text(encoding='utf-8')
        rect = body(source, 'static void mp6_ws_extend_rect_mode(')
        self.assertIn('const BOOL mirrorTiles = g_mp6WsRectMirrorTiles;', rect)
        self.assertIn('if (mirrorTiles && (tile & 1) == 0) {', rect)
        self.assertIn('copy.tileInnerUV[j] = copy.uv[j] = edge.uv[j];', rect)
        # Only the new entry point raises the flag; existing atlas tiles are unchanged.
        wrapper = body(source, 'void mp6_widescreen_extend_mirror_tiled_rim(')
        self.assertIn('g_mp6WsRectMirrorTiles = TRUE;', wrapper)
        self.assertTrue(wrapper.rstrip().endswith('g_mp6WsRectMirrorTiles = FALSE;'))
        self.assertEqual(source.count('g_mp6WsRectMirrorTiles = TRUE;'), 1)


if __name__ == '__main__':
    unittest.main()
