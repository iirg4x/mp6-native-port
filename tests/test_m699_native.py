"""Compile actual patched m699 callbacks against their registered native records."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from tools import apply_patches, build

ROOT = Path(__file__).resolve().parents[1]
SELFTEST = ROOT / 'tests/native/m699_collision_callback_selftest.c'
MODULE = 'REL/m699Dll/'
STRICT_FLAGS = (
    '-Werror=implicit-function-declaration',
    '-Werror=incompatible-function-pointer-types',
    '-Werror=incompatible-pointer-types',
    '-Werror=int-conversion',
    '-Werror=pointer-to-int-cast',
    '-Werror=int-to-pointer-cast',
    '-Werror=return-type',
)


def function(source, declaration):
    """Extract a complete actual function, including nested branch bodies."""
    match = re.search(r'^' + re.escape(declaration) + r'\n\{', source, re.M)
    if match is None:
        raise AssertionError('Missing patched callback: ' + declaration)
    depth, end = 1, match.end()
    while depth and end < len(source):
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    if depth:
        raise AssertionError('Unbalanced callback: ' + declaration)
    return source[match.start():end]


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise AssertionError('Expected one callback template marker: ' + old)
    return source.replace(old, new)


class M699NativeCallbacks(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.decomp = apply_patches.require_pinned_decomp(build.DECOMP)

    def subject(self):
        player = apply_patches.generated_source(self.decomp, 'src/' + MODULE + 'player.c')
        model = apply_patches.generated_source(self.decomp, 'src/' + MODULE + 'model.c')
        callback = function(player,
            's32 fn_1_AA54(M699CollisionRecord *motion, M699CollisionRecord *event)')
        callback = 'static ' + callback.replace('fn_1_AA54(', 'm699_callback_under_test(', 1)
        self.assertIn('eventWork->shape.box.maximum.y', callback)
        for original, spy in (
            ('fn_8006A030', 'm699_test_pad'),
            ('fn_1_753C', 'm699_test_effect'),
            ('fn_1_14ACC', 'm699_test_camera_query'),
            ('fn_1_14B68', 'm699_test_camera_set'),
        ):
            callback = re.sub(r'\b' + original + r'\b', spy, callback)

        sound_types = []
        for name in ('M699EventSource', 'M699SoundEvent', 'M699SoundWork'):
            match = re.search(r'typedef struct \w+ \{\n[^}]+\} ' + name + ';', model)
            self.assertIsNotNone(match, 'Missing actual private sound view: ' + name)
            sound_types.append(match.group())
        sound = function(model,
            's32 fn_1_120C4(M699EventSource *source, M699SoundEvent *event)')
        sound = 'static ' + sound.replace('fn_1_120C4(', 'm699_sound_under_test(', 1)
        sound = re.sub(r'\bPSVECMag\b', 'm699_test_magnitude', sound)
        sound = re.sub(r'\bfn_1_435C\b', 'm699_test_sound', sound)
        template = SELFTEST.read_text(encoding='utf-8')
        template = replace_once(template,
            'static s32 m699_callback_under_test(M699CollisionRecord *motion,\n'
            '                                    M699CollisionRecord *event);', callback)
        template = replace_once(template, '/* M699_SOUND_TYPES */', '\n\n'.join(sound_types))
        return replace_once(template, '/* M699_SOUND_FUNCTION */', sound)

    def compile_run(self, subject, expected_success=True):
        with tempfile.TemporaryDirectory(prefix='m699-native-', dir=ROOT / 'build') as temporary:
            directory = Path(temporary)
            # The actual patched complete module declarations take precedence
            # over generated build copies. No apply_all or scratch-tree input.
            include = directory / 'include'
            for name in ('collision.h', 'm699_work_record_prefix_v3.h', 'm699_natural_views.h'):
                relative = 'include/' + MODULE + name
                header = directory / relative
                header.parent.mkdir(parents=True, exist_ok=True)
                header.write_text(apply_patches.generated_source(self.decomp, relative), encoding='utf-8')
            source = directory / 'm699_callbacks.c'
            source.write_text(subject, encoding='utf-8')
            exe = directory / 'm699_callbacks.exe'
            command = [build.ZIG, 'cc', '-I', str(include),
                *[flag for flag in build.COMMON_FLAGS if flag != '-w'],
                *STRICT_FLAGS, '-O2', '-fno-strict-aliasing', '-UNDEBUG',
                str(source), '-o', str(exe)]
            result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, timeout=120)
            (directory / 'compile.log').write_text(result.stdout + result.stderr, encoding='utf-8')
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=10)
            (directory / 'run.log').write_text(result.stdout + result.stderr, encoding='utf-8')
            if expected_success:
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            else:
                self.assertNotEqual(result.returncode, 0,
                    'The sentinel fixture did not catch the original alias error.\n' +
                    result.stdout + result.stderr)

    def test_registered_actor_and_box_callbacks(self):
        self.compile_run(self.subject())

    def test_box_duration_does_not_use_actor_saved_position(self):
        # Both fields were PPC +0x34; only the box maximum remains correct
        # after pointer widening. Verify this regression fixture distinguishes them.
        mutant = replace_once(self.subject(), 'eventWork->shape.box.maximum.y',
            'eventWork->shape.actor.savedPosition.y')
        self.compile_run(mutant, expected_success=False)


if __name__ == '__main__':
    unittest.main()
