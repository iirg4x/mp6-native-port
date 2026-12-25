"""The regional camera-effect copies must preserve the shader's image footprint."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build


ROOT = Path(__file__).resolve().parents[1]


def definition(source, start):
    first = source.index(start)
    return source[first:source.index("\n}", first) + 2]


class CameraPostRegionsTests(unittest.TestCase):
    def test_fractional_camera_and_filter_halo(self):
        renderer = (ROOT / "third_party/aurora/lib/gfx/common.cpp").read_text(encoding="utf-8")
        scene = (ROOT / "src/gx/scene_post.cpp").read_text(encoding="utf-8")
        api = (ROOT / "third_party/aurora/include/aurora/gfx.hpp").read_text(encoding="utf-8")
        scopes = "\n".join((
            definition(api, "struct ResolveRegion {") + ";",
            definition(scene, "struct Area {") + ";",
            definition(scene, "struct PixelRegion {") + ";",
            definition(renderer, "static ClipRect snapshot_bounds("),
            definition(scene, "PixelRegion pixel_region("),
        ))
        subject = r"""
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>
struct ClipRect { int32_t x, y, width, height; };
""" + scopes + r"""
int main() {
    const Area a{.5001f, .0004f, .998f, .4993f};
    const auto motion = pixel_region(a, 1280, 720);
    assert(motion.x == 638 && motion.y == 0 && motion.width == 642 && motion.height == 362);
    const auto depth = snapshot_bounds({a.left, a.top, a.right, a.bottom, .0045f}, 1280, 720);
    assert(depth.x == 634 && depth.y == 0 && depth.width == 646 && depth.height == 366);
    const auto negative = snapshot_bounds({-.02f, .3333f, .25f, 1.2f, .0045f}, 2560, 1440);
    assert(negative.x == 0 && negative.y == 470 && negative.width == 649 && negative.height == 970);
    assert(snapshot_bounds({0, 0, 1, 1}, 2560, 1440).width == 0); // whole attachment
    assert(snapshot_bounds({0.6f, 0, 0.4f, 1}, 2560, 1440).width == 0);
    assert(snapshot_bounds({0, 0, 0.5f, 0.5f, -1}, 2560, 1440).width == 0);
    assert(snapshot_bounds({0, 0, 0.5f, 0.5f, std::numeric_limits<float>::max()}, 2560, 1440).width == 0);
    const auto motionInvalid = pixel_region({0, 0, std::numeric_limits<float>::quiet_NaN(), 1}, 2560, 1440);
    assert(motionInvalid.width == 2560 && motionInvalid.height == 1440);
}
"""
        with tempfile.TemporaryDirectory(prefix="mp6-camera-regions-") as scratch:
            source = Path(scratch) / "regions.cpp"
            exe = Path(scratch) / "regions.exe"
            source.write_text(subject, encoding="utf-8")
            result = subprocess.run([build.ZIG, "c++", "-std=c++20", "-O2", "-UNDEBUG", str(source), "-o", str(exe)],
                                    capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
