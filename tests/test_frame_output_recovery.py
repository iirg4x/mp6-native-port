"""Exercise the presentation transaction without a GPU or native RT helper."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]
RENDERER = ROOT / "third_party/aurora/lib"


class FrameOutputRecovery(unittest.TestCase):
    def test_only_the_matching_raster_present_releases_pending_packets(self):
        source = ROOT / "tests/native/frame_output_recovery_selftest.cpp"
        with tempfile.TemporaryDirectory(prefix="frame-output-", dir=ROOT / "build") as tmp:
            executable = Path(tmp) / "test.exe"
            compiled = subprocess.run(
                [build.ZIG, "c++", "-std=c++20", "-UNDEBUG", "-I" + str(RENDERER / "gfx"),
                 str(source), "-o", str(executable)], capture_output=True, text=True, timeout=90
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)

            result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_rejected_packets_skip_output_without_skipping_graphics_cleanup(self):
        aurora = (RENDERER / "aurora.cpp").read_text(encoding="utf-8")
        held = aurora[aurora.index("static void present_held_frame"):aurora.index("void end_frame() noexcept")]
        self.assertLess(held.index("frame_output_allows_present"), held.index("GetCurrentTexture"))
        self.assertLess(held.index("g_surface.Present()"), held.index("frame_output_presented"))

        callback = aurora[aurora.index("const auto frameOutput = gfx::worker_frame_output()"):]
        self.assertIn("showOutput ? gfx::upscale::evaluate", callback)
        self.assertLess(callback.index("frame_output_allows_present"), callback.index("GetCurrentTexture"))
        self.assertLess(callback.index("g_queue.Submit(1, &buffer)"), callback.index("g_surface.Present()"))
        self.assertLess(callback.index("g_surface.Present()"), callback.index("frame_output_presented"))

        common = (RENDERER / "gfx/common.cpp").read_text(encoding="utf-8")
        finalizer = common[common.index("for (const auto& op : packet.deferredOps)"):
                           common.index("uint32_t current_frame()")]
        before_callback = finalizer.index("g_workerFrameOutput = packet.output;")
        self.assertLess(finalizer.index("encode_op("), before_callback)
        self.assertLess(before_callback, finalizer.index("recycle_frame_packet(packet)"))
        for cleanup in ("raytracing::after_submit", "g_frameSlots.release", "map_staging_buffer"):
            self.assertLess(finalizer.index("callback(encoder)"), finalizer.index(cleanup))


if __name__ == "__main__":
    unittest.main()
