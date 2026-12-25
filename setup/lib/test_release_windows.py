"""Windows optimized-profile isolation and artifact provenance regressions."""
import json
import pathlib
import subprocess
import sys
import unittest
from unittest import mock

from setup.lib import step_aurora
from tools import build

ROOT = pathlib.Path(__file__).resolve().parents[2]


class WindowsReleaseTests(unittest.TestCase):
    def test_portable_player_uses_only_launcher_content_paths(self):
        flags = ['-O2', '-DMP6_DVD_FILES_ROOT="C:/build/disc/files"',
                 '-DMP6_DVD_FST_PATH="C:/build/disc/sys/fst.bin"', '-DMP6_DVD_ROOT_EXPLICIT=1']
        portable = build.windows_portable_flags(flags)
        self.assertEqual([f for f in portable if f.startswith('-DMP6_DVD_')], [
            '-DMP6_DVD_FILES_ROOT="content/GP6E01/files"',
            '-DMP6_DVD_FST_PATH="content/GP6E01/sys/fst.bin"',
            '-DMP6_DVD_ROOT_EXPLICIT=0',
        ])
        self.assertIn('-DMP6_PORTABLE_PLAYER=1', portable)
        self.assertIn('-O2', portable)
        self.assertIn('-DMP6_DVD_ROOT_EXPLICIT=1', flags)
        for path in (build.NATIVE_ROOT, build.DECOMP, build.PATCHED_SRC_DIR):
            self.assertIn(f'-fmacro-prefix-map={path}=.', portable)
        with self.assertRaises(ValueError):
            build.configure_windows('debug', portable=True)
        self.assertEqual(build.windows_portable_link_items(
            ['-ldbghelp', 'tracy-build/libTracyClient.a', '-lpsapi', 'librmlui.a']),
            ['-lpsapi', 'librmlui.a'])

    def test_player_links_exclude_profilers_and_ui_debugger(self):
        inputs = ['libaurora.a', 'tracy-build/libTracyClient.a',
                  'lib/librmlui_debugger.a', 'lib/librmlui.a', '-lz']
        self.assertEqual(build.player_link_items(inputs),
                         ['libaurora.a', 'lib/librmlui.a', '-lz'])

    def test_portable_profile_isolates_objects_and_rewrites_both_compiler_profiles(self):
        portable = self.profile('release', portable=True)
        self.assertEqual(pathlib.Path(portable['objects']), ROOT / 'build' / 'obj-release-portable')
        for group in ('common', 'aurora'):
            self.assertIn('-DMP6_PORTABLE_PLAYER=1', portable[group])
            self.assertIn('-DMP6_DVD_ROOT_EXPLICIT=0', portable[group])
            self.assertIn('-DMP6_DVD_FILES_ROOT="content/GP6E01/files"', portable[group])
            self.assertIn('-DAURORA_PLAYER_BUILD=1', portable[group])

    def test_live_aa_hook_stays_outside_the_vendored_webgpu_namespace(self):
        dependency = pathlib.Path(step_aurora.common.AURORA_DIR)
        source = (dependency / 'lib/webgpu/gpu.cpp').read_text(encoding='utf-8')
        hook = 'extern "C" void mp6_aurora_set_aa('
        self.assertEqual(source.count(hook), 1)
        self.assertGreater(source.index(hook),
                           source.index('} // namespace aurora::webgpu'))

    def profile(self, name, *, portable=False):
        script = (
            'import json; from tools import build as b; '
            f'b.configure_windows({name!r}, portable={portable!r}); '
            'print(json.dumps(dict(configuration=b.WINDOWS_CONFIGURATION, '
            'objects=b.OBJ_DIR, common=b.COMMON_FLAGS, aurora=b.AURORA_FLAGS, '
            'tree=b.AURORA_BUILD_RMLUI, libs=b._resolve_aurora_link_items(), '
            'dlls=b.AURORA_RUNTIME_DLLS, stamp=b.AURORA_ARTIFACT_STAMP)))'
        )
        return json.loads(subprocess.check_output([sys.executable, '-c', script], cwd=ROOT, text=True))

    def test_release_optimizes_both_game_and_host_without_fast_math(self):
        release = self.profile('release')
        for flavor in ('common', 'aurora'):
            for flag in ('-O2', '-fno-strict-aliasing', '-DNDEBUG', '-g', '-gcodeview'):
                self.assertIn(flag, release[flavor])
            self.assertNotIn('-ffast-math', release[flavor])
        self.assertIn('-fwrapv', release['common'])

    def test_release_is_local_and_cannot_replace_debug_artifacts(self):
        release, debug = self.profile('release'), self.profile('debug')
        self.assertEqual(pathlib.Path(release['objects']), ROOT / 'build' / 'obj-release')
        self.assertEqual(pathlib.Path(debug['objects']), ROOT / 'build' / 'obj')
        tree = ROOT / 'build' / 'aurora-release'
        self.assertEqual(pathlib.Path(release['tree']), tree)
        self.assertEqual(pathlib.Path(release['stamp']).parent, tree)
        self.assertIsNone(debug['stamp'])
        for library in release['libs']:
            if not library.startswith('-'):
                self.assertTrue(pathlib.Path(library).is_relative_to(tree), library)
        for old_name in ('libpng16d.', 'libfmtd.a', 'libfreetyped.a'):
            self.assertNotIn(old_name, repr(release['libs']) + repr(release['dlls']))
        self.assertNotIn('-O2', debug['common'])

    def test_headless_hsfdraw_uses_a_separate_windows_object(self):
        source = "src/game/hsfdraw.c"
        with mock.patch.multiple(
            build,
            game_sources=lambda: [(source, [])],
            board_sources=list,
            native_rel_sources=list,
            resolve_source=lambda path: path,
            verify_host_section_sources=lambda: None,
        ):
            def hsfdraw(headless, android=False):
                return next(unit for unit in build.collect_units(headless, android=android)
                            if unit[0] == source)

            graphical = (source, [], "game_hsfdraw.o", "common")
            headless = (source, ["-DMP6_HEADLESS_BUILD"], "game_hsfdraw_headless.o", "common")
            self.assertEqual(hsfdraw(False), graphical)
            self.assertEqual(hsfdraw(True), headless)
            self.assertEqual(hsfdraw(False), graphical)
            self.assertEqual(hsfdraw(True, android=True), graphical)

    def test_debug_stamp_cannot_authorize_release_link(self):
        build = mock.Mock(AURORA_ARTIFACT_STAMP='local-stamp.json', WINDOWS_CONFIGURATION='release')
        stamp = {'artifact_stamp_version': step_aurora.ARTIFACT_STAMP_VERSION}
        with mock.patch.object(step_aurora, 'read_stamp', return_value=stamp) as reader:
            problems = step_aurora.verify_link_inputs('windows', build_module=build, check_fingerprint=False)
        reader.assert_called_once_with('local-stamp.json')
        self.assertEqual(len(problems), 1)
        self.assertIn('optimization configuration', problems[0])

    def test_changed_release_recipe_is_rejected_before_artifact_lookup(self):
        build = mock.Mock(AURORA_ARTIFACT_STAMP='local-stamp.json', WINDOWS_CONFIGURATION='release')
        stamp = {'artifact_stamp_version': step_aurora.ARTIFACT_STAMP_VERSION,
                 'windows_configuration': 'release', 'windows_release_fingerprint': 'old'}
        with mock.patch.object(step_aurora, 'read_stamp', return_value=stamp), \
                mock.patch.object(step_aurora, 'windows_release_fingerprint', return_value='new'), \
                mock.patch.object(step_aurora, '_profile_paths') as resolver:
            problems = step_aurora.verify_link_inputs('windows', build_module=build, check_fingerprint=False)
        resolver.assert_not_called()
        self.assertIn('release recipe/patch fingerprint mismatch', problems[0])


if __name__ == '__main__':
    unittest.main()
