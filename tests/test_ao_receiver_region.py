"""The AO scissor must retain every visible receiver, including fractional split cameras."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]

SOURCE = r"""
#include "ao_receiver_region.hpp"
#include <cassert>
#include <limits>
#include <random>

using namespace mp6::ao;

int main() {
    float full[] = {0, 0, 1, 1};
    float viewport[] = {-0.238f, 0, 1, 1};
    float scissor[] = {0, 0, 0.497f, 1};
    assert(whole_view(full,full));
    assert(!whole_view(viewport,full) && !whole_view(full,scissor));
    float almost[] = {0,0,1,std::nextafter(1.f,0.f)};
    assert(!whole_view(full,almost) && !whole_view(almost,full));
    assert(!receiver_region(1200, 750, full, full).clipped(1200, 750));
    assert(!ReceiverRegion{}.clipped(1200, 750));
    const auto r = receiver_region(1200, 750, viewport, scissor);
    assert(r.clipped(1200, 750) && !r.clipped(1920, 1200));
    assert(!r.x && !r.y && r.width == 598 && r.height == 750);
    scissor[0] = 1.1f;
    assert(!receiver_region(1200, 750, full, scissor).width);
    scissor[0] = std::numeric_limits<float>::quiet_NaN();
    assert(!receiver_region(1200, 750, full, scissor).clipped(1200, 750));

    // The clear border must include the complete seven-tap blur and
    // the bilinear reconstruction on both sides of the split.
    auto covered=[](const CameraImage &image, const ReceiverRegion &rect) {
        assert(image.x+image.width<=rect.targetWidth && image.y+image.height<=rect.targetHeight);
        assert(image.x<=(rect.x>3 ? rect.x-3 : 0));
        assert(image.y<=(rect.y>3 ? rect.y-3 : 0));
        assert(image.x+image.width>=std::min(rect.targetWidth,rect.x+rect.width+3));
        assert(image.y+image.height>=std::min(rect.targetHeight,rect.y+rect.height+3));
    };
    CameraWindows windows;
    const ReceiverRegion left{1200,750,0,0,598,373}, right{1200,750,602,377,598,373};
    for (unsigned f=1; f<=10; ++f) {
        for (auto view : {left,right}) {
            const auto work=windows.select(f,1200,750,view);
            covered(work,view);
            assert(work.width==(f<=8 ? 1200 : 608));
            assert(work.height==(f<=8 ? 750 : 384));
        }
    }
    // Growing views need the larger allocation immediately. Alternating
    // sizes within a frame settle on the maximum, including odd displays.
    const auto whole=windows.select(10,1200,750,receiver_region(1200,750,full,full));
    assert(!whole.x && !whole.y && whole.width==1200 && whole.height==750);
    const ReceiverRegion narrow{1199,749,0,0,404,749}, wide{1199,749,408,0,791,749};
    for (unsigned f=11; f<40; ++f) {
        for (auto view : {narrow,wide}) {
            const auto work=windows.select(f,1199,749,view);
            covered(work,view);
            if (f>=19) assert(work.width==800 && work.height==749);
        }
    }
    const auto reset=windows.select(40,800,500,{});
    assert(!reset.x && !reset.y && reset.width==800 && reset.height==500);

    std::mt19937 rng(615);
    std::uniform_real_distribution<float> start(-0.6f, 1.1f), span(0.0f, 1.6f);
    for (int n = 0; n < 4096; ++n) {
        const uint32_t size = 1 + rng() % 3000;
        const auto v = start(rng), w = span(rng), s = start(rng), t = span(rng);
        uint32_t first, last;
        receiver_axis(size, v, w, s, t, first, last);
        assert(first <= last && last <= size);
        const ReceiverRegion rect{size,size,first,first,last-first,last-first};
        covered(camera_image(size,size,rect),rect);
        covered(windows.select(n/4,size,size,rect),rect);
        // Test a reduced centre and the full-resolution pixels sharing it.
        for (uint32_t scale : {1u, 2u, 3u}) {
            const uint32_t fullSize = size * scale + (n % 2);
            for (uint32_t i = 0; i < fullSize; ++i) {
                const float uv = (float(i) + 0.5f) / float(fullSize);
                if (uv >= v && uv < v+w && uv >= s && uv < s+t) {
                    const uint32_t pixel = uint32_t(uv * float(size));
                    assert(pixel >= first && pixel < last);
                }
            }
        }
    }
}
"""


class ReceiverRegion(unittest.TestCase):
    def test_conservative_reduced_and_full_resolution_bounds(self):
        with tempfile.TemporaryDirectory(prefix="ao-region-") as temp:
            source = Path(temp) / "region.cpp"
            source.write_text(SOURCE, encoding="utf-8")
            exe = source.with_suffix(".exe")
            subprocess.run([build.ZIG, "c++", "-std=c++20", "-O2", "-UNDEBUG",
                            "-Isrc/gx", str(source), "-o", str(exe)],
                           check=True, cwd=ROOT, timeout=90)
            subprocess.run([str(exe)], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
