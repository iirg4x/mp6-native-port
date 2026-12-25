"""Android's clean shutdown ends with _exit, after the port's own exit work.

exit() runs every library's static destructors, the vendor graphics
libraries' included, while the platform's UI render thread still draws the
activity window through them: a Mali tablet faulted in the gralloc mapper
(Surface::queueBuffer -> Gralloc5Mapper::setDataspace) about 130 ms after
"shutting down Aurora". Exit work the port needs registers with mp6_at_exit
(include/mp6_exit.h) so that shutdown can run it itself."""
from pathlib import Path
import re
import unittest

from tests.build_profiles import PROFILES
from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding='utf-8')


class AndroidCleanExit(unittest.TestCase):
    def test_shutdown_runs_exit_work_then_exits_without_destructors(self):
        body = function(read('src/gx/aurora_bridge.c'), 'mp6_clean_shutdown_exit')
        android = body[body.index('#ifdef __ANDROID__'):body.index('#else')]
        order = [android.index(s) for s in ('mp6_exit_work_run();', 'aurora_card_flush();',
                                             'fflush(NULL);', '_exit(0);')]
        self.assertEqual(order, sorted(order))
        self.assertNotIn('exit(0);', android.replace('_exit(0);', ''))
        self.assertLess(body.index('aurora_shutdown();'), body.index('#ifdef __ANDROID__'))

    def test_port_exit_work_uses_mp6_at_exit(self):
        required = {'src/dvd/dvd_files.c'}
        if True in PROFILES:
            required.update(('src/diag/perf_capture.c', 'src/host/coro_arena.c',
                             'src/hsf/mp6_native_draw.c', 'src/hsf/mp6_native_model.c'))
        registered = set()
        # Check every callback that survives this build's source export.
        for path in (ROOT / 'src').rglob('*.c'):
            rel = path.relative_to(ROOT).as_posix()
            if rel.endswith(('host_win32.c', 'host_android.c')):
                continue
            text = path.read_text(encoding='utf-8', errors='replace')
            self.assertIsNone(re.search(r'(?<![\w_])atexit\s*\(', text), rel)
            if re.search(r'\bmp6_at_exit\s*\(', text):
                self.assertIn('#include "mp6_exit.h"', text, rel)
                registered.add(rel)
        self.assertFalse(required - registered, required - registered)

    def test_exit_list_lives_in_the_android_host(self):
        host = read('src/host/host_android.c')
        self.assertIn('int mp6_at_exit(void (*fn)(void))', host)
        self.assertIn('void mp6_exit_work_run(void)', host)
        self.assertLess(host.index('#include "mp6_exit.h"'), host.index('#include "mp6_host_section.h"'))
        header = read('include/mp6_exit.h')
        self.assertIn('#define mp6_at_exit(fn) atexit(fn)', header)


if __name__ == '__main__':
    unittest.main()
