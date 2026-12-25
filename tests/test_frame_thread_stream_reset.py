"""A stream reset with the frame thread started keeps the picture going.

Changing the picture preset in the settings menu changes the shadow quality,
and the launcher applies that at the next event drain with
mp6_fi_savestate_reset() -- with the frame thread started, at the tick's
hand-over. The reset counts seals from 1 again, but the frame thread kept the
pose of the last frame it built on the old count: every frame posed after it
was "nothing newer to show", so the picture froze while the game and its
sound ran on (a Mali tablet at 120 Hz, the first GPU of its kind the frame
thread ran on). The reset also freed the tick just sealed before the frame
thread had decoded its frame.
"""
from pathlib import Path
import unittest

from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT/'src/gx/frame_interp.c').read_text(encoding='utf-8', errors='replace')
# The frame thread's own definitions (before them are the empty stubs of
# builds without it).
THREAD = SOURCE[SOURCE.index(' * Frame thread (see the s_ft* state'):]


class FrameThreadStreamReset(unittest.TestCase):
    def test_reset_quiesces_first_and_restarts_the_poses(self):
        reset = function(SOURCE, 'mp6_fi_savestate_reset')
        quiesce = reset.index('fi_ft_quiesce();')
        # Before anything the frame thread reads is freed.
        self.assertLess(quiesce, reset.index('free(s_streams[i].data)'))
        self.assertLess(quiesce, reset.index('s_latest = -1'))
        # After the seal count is back at 0.
        self.assertLess(reset.index('s_sealCounter = 0'), reset.index('fi_ft_timeline_reset();'))

    def test_timeline_reset_forgets_the_last_pose(self):
        body = function(THREAD, 'fi_ft_timeline_reset')
        self.assertIn('s_ftLastPose = -1', body)
        self.assertIn('s_ftLastShowNs = 0', body)
        self.assertIn('s_ftLastSlotNs = 0', body)
        self.assertIn('s_ftClockNs = 0', body)

    def test_quiesce_parks_and_decodes_the_sealed_tick(self):
        body = function(THREAD, 'fi_ft_quiesce')
        park = body.index('mp6_ft_park();')
        undecoded = body.index('if (s_ftTickUndecoded)', park)
        resume = body.index('mp6_ft_resume(1);', undecoded)
        # Left parked: the next hand-over resumes it as usual.
        self.assertIn('mp6_ft_park();', body[resume:])
        self.assertTrue(body.rstrip().endswith('}'))

    def test_a_sealed_tick_is_decoded_once(self):
        seal = function(THREAD, 'mp6_ft_seal')
        self.assertIn('s_ftTickUndecoded = 1;', seal)
        tick = function(THREAD, 'fi_ft_tick_frame')
        check = tick.index('if (!s_ftTickUndecoded) return;')
        self.assertLess(check, tick.index('s_ftTickUndecoded = 0;'))
        self.assertLess(tick.index('s_ftTickUndecoded = 0;'), tick.index('aurora_begin_frame()'))

    def test_savestates_quiesce_the_frame_thread_too(self):
        begin = function(THREAD, 'mp6_ft_begin_tick')
        self.assertIn('mp6_savestate_before_action = fi_ft_quiesce;', begin)

    def test_builds_without_the_frame_thread_have_both(self):
        stubs = SOURCE[SOURCE.index('#ifndef MP6_FRAME_THREAD\n/* Builds without'):SOURCE.index(' * Frame thread (see the s_ft* state')]
        self.assertIn('static void fi_ft_quiesce(void) {}', stubs)
        self.assertIn('static void fi_ft_timeline_reset(void) {}', stubs)


if __name__ == '__main__':
    unittest.main()
