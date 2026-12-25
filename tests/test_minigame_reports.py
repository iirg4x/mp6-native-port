"""Check report-only work at the actual recovered game source boundary."""
from pathlib import Path
import re
import subprocess
import unittest

from tests.build_profiles import PROFILES, compiler_flags
from tools import apply_patches, build

# Several owners compile the same framework sources for separate minigames.
# Check each implementation once, before those generated C++ wrappers.
SOURCES = (
    'game/charman.c',
    'REL/framework/thread.cpp', 'REL/framework/event.cpp',
    'REL/framework/chara_motion.cpp', 'REL/framework/gxdl.cpp',
    'REL/m603DLL/player.cpp', 'REL/m603DLL/singleton_lifetime.cpp',
    'REL/m611DLL/motion_candidates.cpp', 'REL/m617dll/scene.c', 'REL/m617dll/sequence.c',
    'REL/m623DLL/item_effects.cpp', 'REL/m623DLL/scene_models.cpp', 'REL/m648DLL/scene.cpp',
    'REL/m653DLL/camera_controller.cpp', 'REL/m660dll/main.c', 'REL/m660dll/routes.c',
    'REL/m661dll/main.c', 'REL/m662dll/main.c', 'REL/m663dll/game.c', 'REL/m663dll/main.c',
)


class MinigameReports(unittest.TestCase):
    def test_recovered_prints_and_timing_are_absent_from_the_player(self):
        root = apply_patches.require_pinned_decomp()
        sources = [apply_patches.generated_source(root, 'src/' + path) for path in SOURCES]
        # Isolate each file's feature guards. Some owners normally compile
        # into separate namespaces and cannot share SDK header declarations.
        code = re.sub(r'^[ \t]*#[ \t]*include\b.*$', '', '\n'.join(sources), flags=re.M)
        for developer in PROFILES:
            with self.subTest(developer=developer):
                out = subprocess.run(
                    [build.ZIG, 'c++', '-E', '-P', '-x', 'c++', *compiler_flags(developer), '-'],
                    input=code, capture_output=True, text=True, check=True, timeout=60,
                    cwd=Path(__file__).resolve().parents[1],
                ).stdout
                for report in ('Time %dmsec', 'OBJ W%d X:', 'delete CThread@', 'Takara',
                               'pattern %d rot%d', 'chk %d %d', '"EVENT_ENV_RESULT_CAM'):
                    self.assertEqual(report in out, developer, report)
                if not developer:
                    self.assertNotRegex(out, r'\bprintf\s*\(\s*"')
                    self.assertNotIn('unusedStackBytes = stackUsage()', out)
                    self.assertNotIn('start = OSGetTick()', out)
                    self.assertNotIn('viewportCameraBits[index], &projected', out)
                    self.assertIn('viewportCameraBits[cameraIndex], &screenPosition', out)
                    self.assertRegex(out, r'void\s+fn_1_15548\(void\)\s*\{\s*\}')
                    self.assertIn('*entry &= mask;', out)
