"""Exercise Aurora's port selection with synthetic gamepad identities."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora/lib'


class ControllerPorts(unittest.TestCase):
    def test_reconnect_and_binding_limits(self):
        inputs = (AURORA / 'input.cpp').read_text(encoding='utf-8')
        pad = (AURORA / 'dolphin/pad/pad.cpp').read_text(encoding='utf-8')
        # Run the production matching, hotplug and binding logic. Only SDL's
        # device inventory and the file read are replaced by the fixture.
        types = inputs[inputs.index('enum class PortPreferenceState'):inputs.index('struct DevicePreference')]
        serial = inputs[inputs.index('std::string normalize_serial'):inputs.index('ControllerIdentity controller_identity')]
        start = inputs.index('enum class IdentityMatch')
        rules = inputs[start:inputs.index('} // namespace', start)]
        start = pad.index('bool is_mouse_scancode')
        keys = pad[start:pad.index('} // namespace', start)]
        with tempfile.TemporaryDirectory(prefix='ports-', dir=ROOT / 'build') as temp:
            work = Path(temp)
            (work / 'port_types.inc').write_text(types + serial, encoding='utf-8')
            (work / 'port_rules.inc').write_text(rules + keys, encoding='utf-8')
            exe = work / 'ports.exe'
            build_result = subprocess.run([
                build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', '-I', str(work),
                str(ROOT / 'tests/native/controller_ports_selftest.cpp'), '-o', str(exe)],
                cwd=ROOT, capture_output=True, text=True, timeout=120)
            self.assertEqual(build_result.returncode, 0, build_result.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == '__main__':
    unittest.main()
