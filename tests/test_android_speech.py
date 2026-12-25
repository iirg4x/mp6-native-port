"""Drive Android speech lifecycle callbacks with a deterministic main queue."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
JAVA = ROOT / 'packaging/android/app/src/main/java/com/mp6/game'


class AndroidSpeech(unittest.TestCase):
    @unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'JDK required')
    def test_speech_session_lifetime(self):
        # Compile the real state machine against the platform doubles in the
        # fixture. Replace only the imports and the three native callbacks.
        source = (JAVA / 'Mp6Speech.java').read_text(encoding='utf-8')
        source = re.sub(r'^import (?:android\.|org\.libsdl\.).*?;\n', '', source, flags=re.M)
        source, count = re.subn(r'^    static native void native\w+\(.*?\);$', '', source, flags=re.M)
        self.assertEqual(count, 3)
        source = source.replace('public final class Mp6Speech {',
                                'public final class Mp6Speech extends SpeechCallbacks {')
        with tempfile.TemporaryDirectory() as directory:
            subject = Path(directory) / 'Mp6Speech.java'
            subject.write_text(source, encoding='utf-8')
            for cmd in (['javac', '-encoding', 'UTF-8', '-proc:none', '--release', '8', '-d', directory,
                         str(subject), str(ROOT / 'tests/android/Mp6SpeechTest.java')],
                        ['java', '-ea', '-cp', directory, 'com.mp6.game.Mp6SpeechTest']):
                result = subprocess.run(cmd, capture_output=True, text=True, timeout=45)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_activity_owns_recognizer_lifetime(self):
        source = (JAVA / 'Mp6Activity.java').read_text(encoding='utf-8')
        for method, hook in (('onResume', 'resume'), ('onPause', 'pause'), ('onDestroy', 'destroy')):
            with self.subTest(method=method):
                body = source.split(f'void {method}()', 1)[1].split('\n    }', 1)[0]
                self.assertIn(f'Mp6Speech.{hook}();', body)
                self.assertIn(f'super.{method}();', body)
