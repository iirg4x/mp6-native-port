"""The frame thread holds a tick frame that renders nearly in full anyway.

A hidden tick frame renders everything up to its last read of the EFB. Party
mode's star tunnel copies the screen into a texture every tick before drawing
its stars, so its hidden tick frames rendered almost the whole scene, and the
next pair's first frame then drew the same picture again (a pair starts at
the pose of its last tick frame): about 180 scene renders a second at 120 Hz,
95 fps on a tablet. Such a tick frame is now held (Aurora keeps two) and
presented in the frame slot of that first frame (fi_ft_show_held)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tests.test_frame_resource_lifetimes import function
from tools import build
from tests.build_profiles import PROFILES, compiler_flags

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


def read(path):
    return Path(path).read_text(encoding='utf-8')


class FrameThreadHold(unittest.TestCase):
    def test_tick_frame_holds_or_hides(self):
        fi = read(ROOT / 'src/gx/frame_interp.c')
        tick = function(fi, 'fi_ft_tick_frame')
        self.assertIn('const int hold = s != NULL && fi_ft_hold_wanted() && aurora_hold_next_frame();', tick)
        self.assertIn('if (!hold) aurora_hide_next_frame();', tick)
        self.assertLess(tick.index('aurora_end_frame();'), tick.index('s_ftHeld[s_ftHeldCount++] = (long long)s->tick * 1000;'))
        self.assertIn('mp6_scene_post_motion_scale(1.0f);', tick)
        self.assertNotIn('fi_ft_show_held', tick)

    def test_held_frame_takes_the_pairs_first_slot(self):
        fi = read(ROOT / 'src/gx/frame_interp.c')
        replay = function(fi, 'fi_ft_replay')
        # After the renderer has room and the slot is known, before a replay is built.
        show_at = replay.index('fi_ft_show_held(show, slot)')
        self.assertRegex(replay[:show_at], r'if \(!ready\)\s*\{[^{}]*\breturn 0;\s*\}')
        self.assertLess(show_at, replay.index('fi_build_replay('))
        self.assertIn('s_ftHeld[0] <= (long long)(cur->tick - 1) * 1000', replay)
        show = function(fi, 'fi_ft_show_held')
        self.assertIn('if (pose <= s_ftLastPose || !aurora_present_held_frame(show + aurora_present_latency_ns())) {', show)
        self.assertIn('(void)aurora_discard_held_frame();', show)
        self.assertIn('s_ftLastPose = pose;', show)
        reset = fi[fi.index('static void fi_ft_timeline_reset(void)\n{'):]
        self.assertIn('fi_ft_drop_held();', reset[:reset.index('\n}\n')])

    def test_backpressure_cannot_starve_held_frames(self):
        fi = read(ROOT / 'src/gx/frame_interp.c')
        replay = function(fi, 'fi_ft_replay')
        # Run through the decision to show a completed frame. A return
        # value of -1 marks entry into the ordinary replay builder.
        start = replay.index('    period = s_ftClockPeriodNs')
        with tempfile.TemporaryDirectory(prefix='frame-hold-', dir=ROOT / 'build') as tmp:
            folder = Path(tmp)
            (folder / 'handoff.inc').write_text(
                function(fi, 'fi_ft_show_held') + '\n' + replay[:start] + '    return -1;\n}\n')
            for tools in PROFILES:
                with self.subTest(tools=tools):
                    exe = folder / f'hold{tools}.exe'
                    result = subprocess.run(
                        [build.ZIG, 'cc', '-std=c11', '-O2', '-UNDEBUG', *compiler_flags(tools), '-I'+str(folder),
                         str(ROOT / 'tests/native/frame_thread_hold_selftest.c'), '-o', str(exe)],
                        capture_output=True, text=True, timeout=120)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
                    self.assertEqual(result.returncode, 0, result.stderr)

    def test_hold_policy(self):
        fi = read(ROOT / 'src/gx/frame_interp.c')
        wanted = function(fi, 'fi_ft_hold_wanted')
        self.assertIn('"MP6_FT_HOLD"', wanted)
        self.assertIn('if (aurora_temporal_upscaling()) return s_ftHolding = 0;', wanted)
        self.assertIn('if (s_ftHolding ? read < 400 : read >= 600) s_ftHolding = !s_ftHolding;', wanted)

    def test_aurora_measures_the_read_share_and_keeps_two_held_frames(self):
        common = read(AURORA / 'lib/gfx/common.cpp')
        self.assertIn('g_drawsAtLastRead = g_drawCallCount;', function(common, 'note_efb_read'))
        self.assertIn('if (frame.hidden || frame.held) {', function(common, 'end_frame'))
        aurora = read(AURORA / 'lib/aurora.cpp')
        self.assertIn('static HeldFrame g_held[2];', aurora)
        self.assertIn('if (holdPresent && g_heldPending < 2) ++g_heldPending;', aurora)
        self.assertIn('HeldFrame* held = oldest_held_frame();', function(aurora, 'present_held_frame'))
        header = read(AURORA / 'include/aurora/aurora.h')
        for decl in ('uint32_t aurora_tick_frame_read_milli(void);', 'int aurora_temporal_upscaling(void);',
                     'int aurora_discard_held_frame(void);'):
            self.assertIn(decl, header)


if __name__ == '__main__':
    unittest.main()
