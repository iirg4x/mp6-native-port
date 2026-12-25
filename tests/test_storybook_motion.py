"""Exercise menu timing, navigation and dirty state without a GPU or wall clock."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tests.test_frame_resource_lifetimes import function
from tools import build

ROOT = Path(__file__).resolve().parents[1]


class StorybookMotion(unittest.TestCase):
    def compile_and_run(self, folder, source, *args):
        exe = folder / 'menu-test.exe'
        driver = 'c++' if source.suffix == '.cpp' else 'cc'
        result = subprocess.run([build.ZIG, driver, *args, '-O2', '-UNDEBUG', '-Iinclude',
                                 str(source), '-o', str(exe)], cwd=ROOT, capture_output=True,
                                text=True, timeout=180)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = subprocess.run([str(exe)], cwd=folder, capture_output=True, text=True, timeout=15)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_motion_navigation_and_invalidation(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as folder:
            self.compile_and_run(Path(folder), ROOT / 'tests/native/storybook_motion_selftest.cpp', '-std=c++20')

    def test_held_images_do_not_get_between_menu_frames(self):
        source = (ROOT / 'src/gx/frame_interp.c').read_text(encoding='utf-8')
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as folder:
            path = Path(folder) / 'frame-order.c'
            decisions = '\n'.join(function(source, name) for name in (
                'fi_ft_drop_held', 'fi_ft_prepare_ui', 'fi_ft_hold_wanted'))
            path.write_text(r"""
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
static int menu, console, recorded, discarded, s_ftHolding, s_ftHeldCount;
static int mp6_launcher_menu_presenting(void) { return menu; }
static int mp6_console_is_open(void) { return console; }
static int aurora_discard_held_frame(void) { ++discarded; return 1; }
static void aurora_ui_record_every(int value) { recorded = value; }
static int aurora_ui_recorded_every(void) { return recorded; }
static int aurora_temporal_upscaling(void) { return 0; }
static uint32_t aurora_tick_frame_read_milli(void) { return 800; }
#define getenv(name) ((const char *)0)
""" + decisions + r"""
int main(void) {
    fi_ft_prepare_ui(1);
    assert(!recorded && fi_ft_hold_wanted());
    // Two pre-menu tick images would otherwise be visible after the book.
    s_ftHeldCount = 2;
    menu = 1;
    fi_ft_prepare_ui(1);
    assert(discarded == 2 && s_ftHeldCount == 0);
    for (int i = 0; i < 180; ++i) {
        fi_ft_prepare_ui(1);
        assert(recorded && !fi_ft_hold_wanted());
    }
    assert(discarded == 2);
    console = 1;
    fi_ft_prepare_ui(1);
    assert(!recorded);
    console = 0;
    fi_ft_prepare_ui(1);
    assert(recorded && !fi_ft_hold_wanted());
    menu = 0;
    fi_ft_prepare_ui(1);
    assert(!recorded && fi_ft_hold_wanted());
    s_ftHeldCount = 1;
    menu = 1;
    fi_ft_prepare_ui(0);
    assert(!recorded && discarded == 3 && s_ftHeldCount == 0);
}
""", encoding='utf-8')
            self.compile_and_run(Path(folder), path)


if __name__ == '__main__':
    unittest.main()
