"""The frame thread runs on Android GPUs that use the AO compatibility schedule.

ao_compatibility_mode() is true on every Android GPU but Qualcomm's. It only
changes how ambient occlusion's passes run, but it used to turn the frame
thread off outright: a Mali tablet with ambient occlusion off built every
frame on the game thread, and its tick frames, waiting for the whole game
step, made up 55% of its late frames. Only ambient occlusion being on may
keep the compatibility schedule from deferring."""
from pathlib import Path
import unittest

from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]


class FrameThreadCompatGpus(unittest.TestCase):
    def test_compat_mode_blocks_only_with_ambient_occlusion_on(self):
        source = (ROOT / 'src/gx/ambient_occlusion.cpp').read_text(encoding='utf-8')
        body = function(source, 'mp6_ft_defer_supported')
        self.assertIn('(!gfx::ao_compatibility_mode() || !mp6_enh_ambient_occlusion())', body)
        self.assertIn('gfx::efb_sample_count() == 1', body)
        self.assertIn('!mp6_rt_batch_enabled()', body)


if __name__ == '__main__':
    unittest.main()
