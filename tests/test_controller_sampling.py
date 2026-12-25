"""Run the real pad sampler and menu event handling with a deterministic clock."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


def section(text, begin, end):
    start = text.index(begin)
    return text[start:text.index(end, start)]


class ControllerSampling(unittest.TestCase):
    def test_gameplay_and_menu_edges(self):
        pad = (AURORA / 'lib/dolphin/pad/pad.cpp').read_text()
        inputs = (AURORA / 'lib/input.cpp').read_text()
        ui = (ROOT / 'src/gx/ui/input.cpp').read_text()
        gameplay = section(inputs, 'void latch_button_down(', 'void remove_controller(')
        gameplay += section(pad, 'static bool gamepad_button_down(', 'static Sint16 _get_axis_value(')
        # Replace only the platform, mapping, touch and document dependencies.
        menu = ''.join(section(ui, a, b) for a, b in [
            ('constexpr double kGamepadRepeatInitialDelay', 'constexpr int kMenuTapFingerCount'),
            ('struct GamepadRepeatState {', 'struct TouchTapFinger {'),
            ('struct GamepadMenuState {', 'TouchTapState sTouchMenuTap;'),
            ('double now_seconds()', 'PADButton pad_button_from_axis('),
            ('void set_pad_button_held(', 'Rml::Input::KeyIdentifier map_pad_button('),
            ('bool is_repeatable_key(', 'void reset_touch_menu_tap('),
            ('void begin_gamepad_key(', '} // namespace'),
            ('void handle_event(', '} // namespace mp6::ui'),
        ])
        with tempfile.TemporaryDirectory(prefix='controller-sampling-', dir=ROOT / 'build') as tmp:
            work = Path(tmp)
            (work / 'pad_sample.inc').write_text(gameplay)
            (work / 'menu_sample.inc').write_text(menu)
            exe = work / 'pad-sample.exe'
            result = subprocess.run([
                build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG',
                '-I', str(work), '-I', str(AURORA / 'include'),
                str(ROOT / 'tests/native/controller_sampling_selftest.cpp'), '-o', str(exe)],
                capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stderr)
