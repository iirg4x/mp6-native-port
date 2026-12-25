"""Exercise the shipped folder importer with a deterministic document provider."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
JAVA = ROOT / 'packaging/android/app/src/main/java/com/mp6/game'


class AndroidTreeImport(unittest.TestCase):
    @unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'JDK required')
    def test_streaming_cancel_and_replace(self):
        # Keep the real importer, progress protocol and filesystem code. Substitute
        # only Android's document interfaces with a synthetic provider.
        source = (JAVA / 'Mp6TreeImport.java').read_text(encoding='utf-8')
        source = re.sub(r'^import android\..*?;\n', '', source, flags=re.M)
        with tempfile.TemporaryDirectory() as directory:
            worker = Path(directory) / 'Mp6TreeImport.java'
            worker.write_text(source, encoding='utf-8')
            for command in (
                ['javac', '-encoding', 'UTF-8', '-proc:none', '--release', '8', '-d', directory,
                 str(worker), str(JAVA / 'Mp6Files.java'), str(JAVA / 'Mp6DiscVisuals.java'),
                 str(ROOT / 'tests/android/Mp6TreeImportTest.java')],
                ['java', '-ea', '-cp', directory, 'com.mp6.game.Mp6TreeImportTest',
                 str(Path(directory) / 'install')],
            ):
                result = subprocess.run(command, capture_output=True, text=True, timeout=45)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
