"""The frame thread forbids host-memory texture reads only while it runs beside the game thread.

Left forbidden after the thread was parked for good (Unlocked FPS turned off in the settings menu),
the game thread's own frames never uploaded a texture again: the next scene drew untextured.
"""
from pathlib import Path
import unittest

from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT/'src/gx/frame_interp.c').read_text(encoding='utf-8', errors='replace')


class FrameThreadHostReads(unittest.TestCase):
    def test_parking_allows_host_reads_again(self):
        # The first definition is the empty one of builds without the frame thread.
        park = function(SOURCE[SOURCE.index('static void fi_ft_main'):], 'mp6_ft_park')
        parked = park.index('mp6_host_sem_wait(&s_ftParkedSem)')
        self.assertIn('aurora_gx_forbid_host_reads(0)', park[parked:])

    def test_thread_forbids_host_reads_after_every_wake(self):
        main = function(SOURCE, 'fi_ft_main')
        wake = main.index('mp6_host_sem_wait(&s_ftWake)')
        forbid = main.index('aurora_gx_forbid_host_reads(1)', wake)
        # Outside the synchronised frame: an unsynchronised resume forbids them too.
        self.assertLess(main.index('(void)fi_ft_replay(1)', wake), forbid)
        self.assertLess(forbid, main.index('continue;', wake))
        self.assertEqual(main.count('aurora_gx_forbid_host_reads(0)'), 0)

    def test_nothing_else_touches_the_switch(self):
        self.assertEqual(SOURCE.count('aurora_gx_forbid_host_reads(1)'), 1)
        self.assertEqual(SOURCE.count('aurora_gx_forbid_host_reads(0)'), 1)


if __name__ == '__main__':
    unittest.main()
