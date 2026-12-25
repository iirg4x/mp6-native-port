"""Compile vendored Aurora draw code and verify direct generated-index writes."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build
from tests.test_frame_resource_lifetimes import frame_stream_source, function


ROOT = Path(__file__).resolve().parents[1]
SELFTEST = ROOT / "tests/native/direct_generated_indices_selftest.cpp"


def replay(target):
    """Aurora's port-modified source (vendored in third_party/aurora)."""
    return (ROOT / "third_party/aurora" / target).read_text(encoding="utf-8", errors="surrogateescape")


def array_upload_source(command_processor):
    start = command_processor.index("struct ArrayUpload {")
    end = command_processor.index("static void invalidate_vertex_cache()", start)
    return command_processor[start:end]


class DirectGeneratedIndices(unittest.TestCase):
    def test_replayed_source_and_native_parity(self):
        self.assertTrue(SELFTEST.is_file())

        cp = replay("lib/gx/command_processor.cpp")
        common = replay("lib/gfx/common.cpp")
        common_hpp = replay("lib/gfx/common.hpp")
        internal = replay("lib/internal.hpp")
        draw_start = cp.index("static void draw_prim")
        draw_end = cp.index("static void handle_draw(", draw_start)
        draw_body = cp[draw_start:draw_end]
        self.assertNotIn("handle_draw_idx_buf", cp)
        self.assertNotIn("handle_draw_unmerged_idxBuf", cp)
        self.assertNotIn("prepare_idx_buffer", cp)
        self.assertIn("gfx::reserve_indices", draw_body)
        self.assertNotIn("gfx::push_indices", draw_body)
        indexed_start = cp.index("} else if (subCmd == GX_AURORA_DRAW_INDEXED)")
        indexed_end = cp.index("} else if (subCmd == GX_AURORA_DEBUG_GROUP_PUSH)", indexed_start)
        self.assertIn("gfx::push_indices", cp[indexed_start:indexed_end])
        self.assertIn("IndexReservation reserve_indices(size_t length, size_t alignment)", common)
        self.assertIn("append_uninitialized(length)", common)
        self.assertIn("IndexReservation reserve_indices(size_t length, size_t alignment);", common_hpp)

        from tests.test_draw_batching import draw_source
        parts = {
            "checks": internal[internal.index("#define FATAL(") : internal.index("#define DEFAULT_FATAL(")],
            "buffer": common_hpp[
                common_hpp.index("class ByteBuffer {") : common_hpp.index("} // namespace aurora")
            ],
            "frame_stream": frame_stream_source(common),
            "reserve": "\n".join([
                function(common, "reserve_indices"),
                function(common, "push_indices").replace(
                    "  return append_frame_stream(",
                    "  ++copiedIndexUploads;\n  return append_frame_stream(",
                ),
                function(common, "push_storage"),
            ]),
            "array_uploads": array_upload_source(cp) + function(cp, "invalidate_vertex_cache"),
            "indices": "\n".join(
                function(cp, name)
                for name in ("drawable_vertex_count", "index_count", "write_idx_buffer")
            ),
            "draws": draw_source(cp),
        }
        with tempfile.TemporaryDirectory(prefix="direct-generated-indices-") as temporary:
            directory = Path(temporary)
            for name, text in parts.items():
                (directory / (name + ".inc")).write_text(text, encoding="utf-8")
            for mode, macros in (("debug", ()), ("release", ("-DMP6_RENDERER_RELEASE",))):
                with self.subTest(mode=mode):
                    executable = directory / f"direct-generated-indices-{mode}.exe"
                    compile_result = subprocess.run(
                        [
                            build.ZIG,
                            "c++",
                            "-std=c++20",
                            "-O2",
                            "-UNDEBUG",
                            *macros,
                            "-I" + str(directory),
                            "-I" + str(ROOT / "third_party/aurora/include"),
                            str(SELFTEST),
                            "-o",
                            str(executable),
                        ],
                        capture_output=True,
                        text=True,
                        timeout=90,
                    )
                    self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
                    run_result = subprocess.run(
                        [str(executable)], capture_output=True, text=True, timeout=60
                    )
                    self.assertEqual(run_result.returncode, 0, run_result.stdout + run_result.stderr)
                    self.assertIn("PASS: direct generated GX indices", run_result.stdout)


if __name__ == "__main__":
    unittest.main()
