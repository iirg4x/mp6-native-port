"""FXAA skips its four dependent taps where its blend direction is exactly zero.

The present pass ("Present + touch UI") runs FXAA over every pixel of the
surface (2960x1848 on the tablet). Where the four corner lumas give a zero
direction, all four second-stage taps land on uv itself, so the filter's result
is the centre texel bit for bit. The shader now returns it directly there
(MP6_FXAA_FLAT_SKIP=0 turns the shortcut off for A/B runs)."""
from pathlib import Path
import re
import unittest

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
GPU = ROOT / 'third_party/aurora/lib/webgpu/gpu.cpp'


def fxaa_region(source):
    return source[source.index('fn apply_fxaa('):source.index('// END FXAA REGION')]


class FxaaFlatSkip(unittest.TestCase):
    def test_shortcut_follows_the_direction_and_precedes_the_taps(self):
        fx = fxaa_region(GPU.read_text(encoding='utf-8'))
        skip = fx.index('if (uniforms.fxaa_flat_skip > 0.5 && dir.x == 0.0 && dir.y == 0.0) {')
        self.assertLess(fx.index('dir.y = ((luma_nw + luma_sw) - (luma_ne + luma_se));'), skip)
        self.assertLess(skip, fx.index('let rgb_a = 0.5 * ('))
        self.assertIn('return rgb_m;', fx[skip:fx.index('let rgb_a = 0.5 * (')])

    def test_native_loads_only_replace_the_five_centered_taps(self):
        source = GPU.read_text(encoding='utf-8')
        fx = fxaa_region(source)
        self.assertEqual(fx.count('fxaa_corner('), 5)
        self.assertEqual(fx.count('textureSampleLevel('), 4)
        corner = source[source.index('fn fxaa_corner('):source.index('fn apply_fxaa(')]
        self.assertIn('if (present_modes == 6u)', corner)
        self.assertIn('sample_by_pixel(pixel + offset)', corner)
        self.assertIn('uv + vec2f(offset) * rcp', corner)
        select = source[source.index('if (uniform.postAaMode == 1 &&'):source.index('g_lastResampleModes = 6;')]
        for requirement in ('BackendType::D3D12', 'vendorID == 0x10de',
                            'viewport.width == float(source.size.width)',
                            'viewport.height == float(source.size.height)',
                            'std::floor(uniform.frameLeft)', 'std::floor(uniform.frameTop)'):
            self.assertIn(requirement, select)

    def test_uniform_layout_and_lever(self):
        source = GPU.read_text(encoding='utf-8')
        block = re.search(r'struct ResampleUniformBlock \{.*?\n\};', source, re.S).group(0)
        self.assertIn('float fxaaFlatSkip = 0.f;', block)
        self.assertIn('float pad[3]{};', block)
        self.assertIn('static_assert(sizeof(ResampleUniformBlock) == 48);', source)
        wgsl = re.search(r'struct Uniforms \{.*?\n\};', source, re.S).group(0)
        self.assertLess(wgsl.index('bloom_strength: f32,'), wgsl.index('fxaa_flat_skip: f32,'))
        self.assertNotIn('vec4<f32>', wgsl)  # a vec4 after 7 scalars would pad the block to 64 bytes
        self.assertIn('.fxaaFlatSkip = fxaa_flat_skip_enabled() ? 1.f : 0.f,', source)
        self.assertIn('uniform.fxaaFlatSkip != g_lastResampleUniform.fxaaFlatSkip', source)
        self.assertIn('std::getenv("MP6_FXAA_FLAT_SKIP")', source)

    def test_capture_ab_composes_the_flipped_shortcut(self):
        aurora = (ROOT / 'third_party/aurora/lib/aurora.cpp').read_text(encoding='utf-8')
        self.assertIn('std::getenv("MP6_FXAA_FLAT_SKIP_AB")', aurora)
        on = aurora.index('webgpu::set_present_flat_skip_ab(true);')
        self.assertLess(on, aurora.index('compose(captureTextureAb.CreateView(), false);'))
        self.assertLess(aurora.index('compose(captureTextureAb.CreateView(), false);'),
                        aurora.index('webgpu::set_present_flat_skip_ab(false);'))
        self.assertIn('const char* captureAbSuffix = ".ab";', aurora)
        self.assertIn('write_frame_capture(captureTextureAb, capturePath + captureAbSuffix);', aurora)
        source = GPU.read_text(encoding='utf-8')
        self.assertIn('flipped.fxaaFlatSkip = uniform.fxaaFlatSkip > 0.5f ? 0.f : 1.f;', source)

    def test_zero_direction_result_is_the_centre_texel_in_float32(self):
        # The shader's arithmetic in float32 at 1:1 (every tap on a texel centre
        # when dir is zero), over 8-bit images with flat, striped and noisy parts.
        rng = np.random.default_rng(6)
        f = np.float32
        weights = np.array([0.299, 0.587, 0.114], dtype=f)
        checked = 0
        for _ in range(4000):
            patch = rng.integers(0, 256, size=(3, 3, 3))
            kind = rng.integers(0, 4)
            if kind == 0:
                patch[:] = patch[1, 1]
            elif kind == 1:
                patch[0, 0] = patch[0, 2] = patch[2, 0] = patch[2, 2]
            elif kind == 2:
                patch[0, 0], patch[2, 2] = patch[0, 2], patch[2, 0]
            img = (patch.astype(f) / f(255))
            nw, ne, sw, se, m = img[0, 0], img[0, 2], img[2, 0], img[2, 2], img[1, 1]
            luma = lambda c: f(np.dot(c, weights))
            lnw, lne, lsw, lse = luma(nw), luma(ne), luma(sw), luma(se)
            dx = f(-((lnw + lne) - (lsw + lse)))
            dy = f((lnw + lsw) - (lne + lse))
            if dx != 0 or dy != 0:
                continue
            checked += 1
            # dir is zero, so every second-stage tap samples m itself.
            rgb_a = f(0.5) * (m + m)
            rgb_b = rgb_a * f(0.5) + f(0.25) * (m + m)
            self.assertTrue(np.array_equal(rgb_a, m))
            self.assertTrue(np.array_equal(rgb_b, m))
        self.assertGreater(checked, 1000)


if __name__ == '__main__':
    unittest.main()
