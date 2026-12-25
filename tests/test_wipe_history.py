"""Exercise the production handoff against the actual held-image discard loop."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tests.build_profiles import compiler_flags
from tools import build

ROOT = Path(__file__).resolve().parents[1]


class WipeHistory(unittest.TestCase):
    def test_new_frame_survives_and_old_frames_do_not(self):
        src = (ROOT / "src/gx/frame_interp.c").read_text(encoding="utf-8")
        seal = src[src.index("void mp6_fi_note_frame_end(void)"):]
        self.assertLess(seal.index("fi_wipe_boundary();"), seal.index("if (!s_active || s_cur < 0) return;"))
        self.assertLess(seal.index("fi_wipe_boundary();"), seal.index("s_prev = s_latest;"))
        self.assertIn("s_wipePhase = -1;", src[src.index("void mp6_fi_savestate_reset(void)"):])

        def function(marker):
            start = src.index(marker)
            return src[start:src.index("\n}", start) + 2]

        with tempfile.TemporaryDirectory(prefix="wipe-history-") as td:
            code = "\n".join(function(m) for m in (
                "static void fi_ft_drop_held(void)\n{",
                "static void fi_ft_timeline_reset(void)\n{",
                "static int s_wipePhase = -1;",
            ))
            (Path(td) / "wipe.inc").write_text(code, encoding="utf-8")
            exe = Path(td) / "wipe.exe"
            subprocess.run([build.ZIG, "cc", "-std=c11", "-O2", "-UNDEBUG", *compiler_flags(),
                            "-I", td, str(ROOT / "tests/native/wipe_history_selftest.c"), "-o", str(exe)],
                           cwd=ROOT, check=True, timeout=120)
            subprocess.run([str(exe)], cwd=ROOT, check=True, timeout=10)
