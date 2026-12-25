"""The mobile AO governor measures the frames that reach the screen.

Smooth mode records each tick frame hidden. Counted as well, a phone showing 71 frames a second on a
120 Hz panel read as 131, so ambient occlusion never stepped down.
"""
from pathlib import Path
import re
import subprocess
import unittest
from tools import build

ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT/'src/gx/ambient_occlusion.cpp').read_text(encoding='utf-8', errors='replace')


class AoGovernorShownFrames(unittest.TestCase):
    def governor(self):
        start = SOURCE.index('// Frame-rate feedback stands in for GPU timers')
        return SOURCE[start:SOURCE.index('g_applyOrdinal = 0;', start)]

    def test_hidden_frames_are_not_counted(self):
        text = self.governor()
        self.assertIn('if (!aurora_frame_hidden()) ++frames;', text)
        self.assertNotIn('\n        ++frames;', text)

    def test_only_current_frame_applications_count_as_ao(self):
        self.assertIn('if (g_applyOrdinal > 0) ++aoFrames;', self.governor())
        self.assertNotIn('g_retainedOrdinal', self.governor())

    def test_slow_phone_on_a_fast_panel_is_not_ignored(self):
        text = self.governor()
        self.assertIn('if (fps < std::min(target * 0.5, 30.0))', text)
        self.assertNotIn('if (fps < target * 0.5)', text)

    def test_android_keeps_selected_ao_grid_bloom_and_camera_effects(self):
        # Inspect the actual target branches. The web path still needs the
        # feedback loop, even though Android never reduces these settings.
        post = (ROOT/'src/gx/scene_post.cpp').read_text(encoding='utf-8')

        def preprocess(macro):
            source = re.sub(r'^\s*#include .*$', '', SOURCE + '\n' + post, flags=re.M)
            result = subprocess.run([build.ZIG, 'c++', '-E', '-P', '-x', 'c++',
                                     '-U_WIN32', '-D' + macro, '-'], cwd=ROOT, input=source,
                                    text=True, capture_output=True, check=True, timeout=60)
            return result.stdout

        android = preprocess('__ANDROID__')
        self.assertIn('mp6_ao_working_size(ctx.targetWidth, ctx.targetHeight, &aoWidth, &aoHeight)', android)
        for token in ['kGovernorLimits', 'g_governorStep.store', 'g_governorLevel', 'MP6_EFFECT_GOVERNOR']:
            self.assertNotIn(token, android)
        for effect in ['bloom', 'motion_blur', 'depth_of_field']:
            self.assertIn('int governed_%s() { return mp6_enh_%s(); }' % (effect, effect), android)
        web = preprocess('__EMSCRIPTEN__')
        for token in ['kGovernorLimits[step]', 'g_governorStep.store', 'g_governorLevel.store']:
            self.assertIn(token, web)


if __name__ == '__main__':
    unittest.main()
