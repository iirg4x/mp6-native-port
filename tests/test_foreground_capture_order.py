"""Run the foreground capture command ordering without a GPU or game assets."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]


class ForegroundCaptureOrder(unittest.TestCase):
    def test_opaque_erasers_stay_between_the_original_foreground_draws(self):
        renderer = ROOT / "third_party/aurora/lib/gx/command_processor.cpp"
        source = renderer.read_text(encoding="utf-8")
        begin = source.index("namespace {\nstruct ForegroundDraw")
        end = source.index("// [MP6] A draw's resolved state", begin)
        fixture = ROOT / "tests/native/foreground_capture_order_selftest.cpp"
        with tempfile.TemporaryDirectory(prefix="foreground-order-", dir=ROOT / "build") as tmp:
            directory = Path(tmp)
            (directory / "foreground_order_subject.inc").write_text(
                source[begin:end], encoding="utf-8")
            executable = directory / "test.exe"
            compiled = subprocess.run(
                [build.ZIG, "c++", "-std=c++20", "-O2", "-UNDEBUG",
                 "-I" + str(directory), str(fixture), "-o", str(executable)],
                capture_output=True, text=True, timeout=90)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)

            result = subprocess.run(
                [str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
