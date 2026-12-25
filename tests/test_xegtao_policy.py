"""CPU and native-wiring contracts for the opt-in XeGTAO preset selector."""

from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
from test_xegtao_parameters import run_cpp


class XeGTAOPolicy(unittest.TestCase):
    def test_pc_default_and_explicit_legacy_override(self):
        run_cpp(r'''
#include <cassert>
#include <cstring>
#include <cstdint>
#define _WIN32 1
#include "gx/xegtao/policy.hpp"
int main() {
    using namespace mp6::xegtao;
    static_assert(default_enabled);
    assert(requested(nullptr));
    assert(requested("1"));
    assert(!requested("0"));
    assert(requested("invalid"));
    assert(requested(""));
}
''')

    def test_android_remains_opt_in(self):
        run_cpp(r'''
#include <cassert>
#include <cstring>
#include <cstdint>
#define __ANDROID__ 1
#include "gx/xegtao/policy.hpp"
int main() {
    using namespace mp6::xegtao;
    static_assert(!default_enabled);
    assert(!requested(nullptr));
    assert(requested("1"));
    assert(!requested("0"));
    assert(!requested("invalid"));
}
''')

    def test_default_all_presets_and_strict_invalid_fallback(self):
        run_cpp(r'''
#include <cassert>
#include <cstring>
#include "gx/xegtao/policy.hpp"

int main() {
    using namespace mp6::xegtao;
    const auto baseline = parse_policy(nullptr, nullptr);
    assert(baseline.policy.quality == Quality::High);
    assert(baseline.policy.denoisePasses == 2);
    assert(!baseline.invalidQuality && !baseline.invalidDenoise);
    const char *names[] = {"low", "medium", "high", "ultra"};
    const char *labels[] = {"Low", "Medium", "High", "Ultra"};
    const char *entries[] = {"CSGTAOLow", "CSGTAOMedium", "CSGTAOHigh", "CSGTAOUltra"};
    const Quality qualities[] = {Quality::Low, Quality::Medium, Quality::High, Quality::Ultra};
    for (unsigned q = 0; q < 4; ++q) {
        for (unsigned passes = 1; passes <= 3; ++passes) {
            const auto parsed = parse_policy(names[q], passes == 1 ? "1" : (passes == 2 ? "2" : "3"));
            assert(valid_policy(parsed.policy));
            assert(parsed.policy.quality == qualities[q]);
            assert(parsed.policy.denoisePasses == passes);
            assert(!parsed.invalidQuality && !parsed.invalidDenoise);
            assert(std::strcmp(quality_name(parsed.policy.quality), labels[q]) == 0);
            assert(std::strcmp(main_entry_point(parsed.policy.quality), entries[q]) == 0);
            // Independently simulate main -> ping-pong denoise, including the
            // mandatory final pass. The composite must consume its destination.
            unsigned written = 0;
            for (unsigned i = 0; i < passes; ++i) written = 1 - written;
            assert(final_ao_index(parsed.policy) == written);
        }
    }
    const char *badQuality[] = {"", "Low", "HIGH", " low", "high ", "Ultra", "1"};
    for (const char *value : badQuality) {
        const auto parsed = parse_policy(value, "1");
        assert(parsed.invalidQuality && !parsed.invalidDenoise);
        assert(parsed.policy.quality == Quality::High);
        assert(parsed.policy.denoisePasses == 1);
    }
    const char *badDenoise[] = {"", "0", "4", "01", "1 ", " 2", "1x", "-1"};
    for (const char *value : badDenoise) {
        const auto parsed = parse_policy("low", value);
        assert(!parsed.invalidQuality && parsed.invalidDenoise);
        assert(parsed.policy.quality == Quality::Low);
        assert(parsed.policy.denoisePasses == 2);
    }
    const auto badBoth = parse_policy("garbage", "garbage");
    assert(badBoth.invalidQuality && badBoth.invalidDenoise);
    assert(badBoth.policy.quality == baseline.policy.quality);
    assert(badBoth.policy.denoisePasses == baseline.policy.denoisePasses);
    assert(!valid_policy({Quality::High, 0}));
    assert(!valid_policy({Quality::High, 4}));
    assert(!valid_policy({static_cast<Quality>(4), 2}));
}
''')

    def test_worker_captures_once_and_composite_uses_final_destination(self):
        # These source contracts cover the actual native path; the isolated GPU
        # harness uses its own resource scheduler and cannot prove this wiring.
        source = (ROOT / "src/gx/ambient_occlusion.cpp").read_text()
        init = source.split("void init_worker(", 1)[1].split("void init_signal_pipelines(", 1)[0]
        self.assertIn("constexpr bool g_xegtaoRequested = mp6::xegtao::default_enabled;", source)
        self.assertIn("if (g_aoLayout) return;", init)
        self.assertNotIn("CreateShaderModule", init)
        self.assertIn("std::max(upstreamWidth, upstreamHeight) >= 16", source)
        self.assertIn("mp6::xegtao::fill_parameters(upstreamWidth, upstreamHeight,", source)
        self.assertIn("upstreamConstants, 64.0f, g_xegtaoPolicy)", source)
        self.assertIn("g_xegtao.initialize(ctx.device, g_xegtaoPolicy)", source)
        self.assertIn("job.upstream.scratch->aoViews[job.upstream.finalAoIndex]", source)
        self.assertIn("make_layout(device, 4)", source)
        self.assertIn("mp6::xegtao::composite_shader()", source)
        shutdown = source.split('extern "C" void mp6_ao_shutdown', 1)[1]
        self.assertIn("if (g_xegtaoRequested) g_xegtao.reset();", shutdown)

    def test_dispatch_covers_denoiser_and_preserves_absolute_coordinates(self):
        run_cpp(r'''
#include "gx/xegtao/dispatch_region.hpp"
#include <cassert>

int main() {
    using mp6::xegtao::dispatch_region;
    constexpr uint32_t ox = 128, oy = 64;
    for (auto width : {1u, 15u, 16u, 17u, 63u, 319u, 891u, 65536u}) {
        for (auto height : {1u, 7u, 8u, 9u, 127u, 501u, 32768u}) {
            for (uint32_t x : {0u, width / 4, width / 2, width - 1}) {
                for (uint32_t y : {0u, height / 4, height / 2, height - 1}) {
                    for (auto w : {1u, width - x}) {
                        for (auto h : {1u, height - y}) {
                            const uint32_t scissor[]{ox + x, oy + y, w, h};
                            const auto r = dispatch_region(width, height, ox, oy, scissor);
                            assert((r.x % 16) == 0 && (r.y % 8) == 0);
                            assert(r.x <= x && r.y <= y);
                            assert(r.x == 0 || (x - r.x >= 6 && x - r.x < 22));
                            assert(r.y == 0 || (y - r.y >= 6 && y - r.y < 14));
                            assert(r.x + r.width == std::min(x + w + 6, width));
                            assert(r.y + r.height == std::min(y + h + 6, height));
                            const auto packed = uint32_t(r.packed_origin());
                            assert((packed & 4095u) * 16 == r.x);
                            assert((packed >> 12) * 8 == r.y);
                            assert(r.x + 22 > x && r.y + 14 > y);
                        }
                    }
                }
            }
        }
    }
    const auto full = [](uint32_t w, uint32_t h, uint32_t x, uint32_t y, uint32_t cw, uint32_t ch) {
        const uint32_t scissor[]{x, y, cw, ch};
        const auto r = dispatch_region(w, h, ox, oy, scissor);
        assert(!r.x && !r.y && r.width == w && r.height == h);
    };
    full(65537, 240, ox + 36, oy, 1, 1);
    full(320, 32769, ox + 36, oy, 1, 1);
    full(320, 240, ox - 1, oy, 1, 1);
    full(320, 240, ox, oy - 1, 1, 1);
    full(320, 240, ox, oy, 0, 1);
    full(320, 240, ox, oy, 1, 0);
    full(320, 240, ox + 320, oy, 1, 1);
    full(320, 240, ox, oy + 240, 1, 1);
    full(320, 240, ox + 300, oy, UINT32_MAX, 1);
    full(320, 240, ox, oy + 220, 1, UINT32_MAX);
}
''')

    def test_native_compiles_one_main_and_always_runs_final_denoise(self):
        source = (ROOT / "src/gx/xegtao/native.hpp").read_text()
        self.assertEqual(source.count("stages[2] = compute_pipeline("), 1)
        self.assertIn("mainCode = shaders::CSGTAOLow;", source)
        self.assertIn("mainCode = shaders::CSGTAOMedium;", source)
        self.assertIn("mainCode = shaders::CSGTAOUltra;", source)
        self.assertIn("const char *mainCode = shaders::CSGTAOHigh;", source)
        self.assertIn("main_entry_point(policy.quality), 2, mainLayout", source)
        encode = source.split("    void encode(", 1)[1]
        self.assertIn("r.finalAoIndex = final_ao_index(policy);", encode)
        self.assertIn("constants.Padding0 = work.packed_origin();", encode)
        self.assertIn("dispatch(encoder, 0, r, {0, 0, width, height}, s.prefilter", encode)
        self.assertIn("dispatch(encoder, 1, r, work, s.normal", encode)
        self.assertIn("dispatch(encoder, 2, r, work, s.main", encode)
        self.assertIn("for (uint32_t i = 0; i + 1 < policy.denoisePasses; ++i)\n"
                      '            dispatch(encoder, 3, r, work, s.denoise[i % 2], 3, 16, 8, "XeGTAO denoise");', encode)
        self.assertIn('dispatch(encoder, 4, r, work, s.denoise[1 - r.finalAoIndex], 3, 16, 8, "XeGTAO final denoise");', encode)
        self.assertIn("std::array<wgpu::Texture, 2> ao;", source)
        self.assertIn("XeGTAO %s: full-resolution direct uint output", source)


if __name__ == "__main__":
    unittest.main()
