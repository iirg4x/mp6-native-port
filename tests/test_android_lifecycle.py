"""Exercise the actual SDL shutdown handlers on a host JDK."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / 'packaging/android/app'
JAVA = APP / 'src/main/java/org/libsdl/app'


class AndroidLifecycle(unittest.TestCase):
    def test_no_java_or_permission_lint_exclusions(self):
        for item in ET.parse(APP / 'lint-baseline.xml').iter('issue'):
            self.assertIn(item.get('id'), {'UnusedAttribute', 'DiscouragedApi', 'DataExtractionRules'})
            for location in item.findall('location'):
                self.assertEqual(location.get('file'), 'src/main/AndroidManifest.xml')

    @unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'JDK required')
    def test_shutdown_and_stale_callbacks(self):
        activity = (JAVA / 'SDLActivity.java').read_text(encoding='utf-8')
        destroy = activity[activity.index('    protected void onDestroy()'):
                           activity.index('    @Override\n    public void onBackPressed()')]
        clipboard = activity[activity.index('class SDLClipboardHandler implements'):]
        audio = (JAVA / 'SDLAudioManager.java').read_text(encoding='utf-8')
        audio = audio[audio.index('class SDLAudioManager'):audio.index('    static void audioSetThreadPriority')]
        audio = audio.replace('class SDLAudioManager {', 'class SDLAudioManager extends AudioEvents {')
        audio = re.sub(r'/\*\* This method is called by SDL using JNI\. \*/\s*$', '', audio)
        fixture = (ROOT / 'tests/android/AndroidLifecycleTest.java').read_text(encoding='utf-8')
        fixture = fixture.replace('/* activity shutdown */', destroy)
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'AndroidLifecycleTest.java'
            source.write_text(fixture + '\n' + clipboard + '\n' + audio + '}\n', encoding='utf-8')
            for cmd in (['javac', '-encoding', 'UTF-8', '-proc:none', '--release', '8',
                         '-d', folder, str(source)],
                        ['java', '-ea', '-cp', folder, 'org.libsdl.app.AndroidLifecycleTest']):
                result = subprocess.run(cmd, capture_output=True, text=True, timeout=45)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
