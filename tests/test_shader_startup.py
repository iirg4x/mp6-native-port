"""Run the launcher's shader handoff with deterministic compiler and window events."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tests.build_profiles import compiler_flags
from tests.test_frame_resource_lifetimes import declaration, function
from tools import build

ROOT = Path(__file__).resolve().parents[1]


class ShaderStartup(unittest.TestCase):
    def test_overlap_on_android_and_windows_and_finish_before_gameplay(self):
        source = (ROOT / 'src/main_native.c').read_text(encoding='utf-8')
        start = source.index('enum Mp6ShaderWarmup {')
        end = source.index('int main(int argc', start)
        main = source[end:]
        self.assertLess(main.index('mp6_begin_shader_warmup(launcherMode)'),
                        main.index('mp6_run_prelaunch((void *)info.window, showMenu, warmup)'))
        self.assertLess(main.index('mp6_run_prelaunch('), main.index('mp6_launcher_apply_game_settings();'))
        self.assertIn('warmup == MP6_WARMUP_BEFORE_MENU && mp6_wait_for_shaders()', main)
        with tempfile.TemporaryDirectory(prefix='player-startup-') as td:
            (Path(td) / 'warmup.inc').write_text(source[start:end], encoding='utf-8')
            exe = Path(td) / 'warmup.exe'
            command = [build.ZIG, 'cc', '-std=c11', '-O2', '-UNDEBUG',
                       *compiler_flags(), '-I', str(ROOT / 'include'), '-I', td,
                       str(ROOT / 'tests/native/shader_startup_selftest.c'), '-o', str(exe)]
            for target in ("android", "windows"):
                flags = ["-DMP6_TEST_WINDOWS_WARMUP=1"] if target == "windows" else []
                with self.subTest(target=target):
                    subprocess.run(command + flags, cwd=ROOT, check=True, timeout=120)
                    subprocess.run([str(exe)], cwd=ROOT, check=True, timeout=15)

    def test_repeat_launch_does_not_wait_for_restore(self):
        source = (ROOT / 'third_party/aurora/lib/gfx/pipeline_cache.cpp').read_text(encoding='utf-8')
        begin = function(source, 'aurora_pipeline_warmup_begin')
        self.assertLess(begin.index('restore_cached_pipelines('), begin.index('g_warmupActive = true'))
        self.assertIn('if (restore_cached_pipelines(background, firstScenes, firstSceneCount)) {\n    return;', begin)
        restore = function(source, 'restore_cached_pipelines')
        self.assertNotIn('collect_uber_configs', restore)
        self.assertNotIn('write_meta', restore)
        with tempfile.TemporaryDirectory(prefix='shader-restore-') as td:
            (Path(td) / 'targets.inc').write_text(declaration(source, 'UberTargets'), encoding='utf-8')
            (Path(td) / 'restore.inc').write_text(function(source, 'request_uber_set') + '\n' + restore,
                                                  encoding='utf-8')
            (Path(td) / 'needed.inc').write_text(function(source, 'aurora_pipeline_warmup_needed'), encoding='utf-8')
            exe = Path(td) / 'restore.exe'
            subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', *compiler_flags(),
                            '-I', td, str(ROOT / 'tests/native/shader_restore_selftest.cpp'), '-o', str(exe)],
                           cwd=ROOT, check=True, timeout=120)
            subprocess.run([str(exe)], cwd=ROOT, check=True, timeout=15)

    def test_material_and_motion_target_matrix(self):
        source = (ROOT / 'third_party/aurora/lib/gfx/pipeline_cache.cpp').read_text(encoding='utf-8')
        start = source.index('template <typename Emit>\nstatic void main_target_variants')
        end = source.index('\n}', start) + 2
        with tempfile.TemporaryDirectory(prefix='shader-targets-') as td:
            (Path(td) / 'variants.inc').write_text(source[start:end], encoding='utf-8')
            helpers = (declaration(source, 'SceneRow'), declaration(source, 'UberTargets'),
                       function(source, 'remap_main_target'), function(source, 'restore_scene_layouts'))
            (Path(td) / 'layouts.inc').write_text('\n'.join(helpers), encoding='utf-8')
            scene = function(source, 'set_pipeline_scene')
            self.assertLess(scene.index('restore_scene_layouts('), scene.index('prewarm_row('))
            self.assertIn('!scene_prewarm_enabled()', function(source, 'prewarm_uber_set'))
            exe = Path(td) / 'targets.exe'
            subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', *compiler_flags(),
                            '-I', td, str(ROOT / 'tests/native/shader_targets_selftest.cpp'), '-o', str(exe)],
                           cwd=ROOT, check=True, timeout=120)
            subprocess.run([str(exe)], cwd=ROOT, check=True, timeout=15)


if __name__ == '__main__':
    unittest.main()
