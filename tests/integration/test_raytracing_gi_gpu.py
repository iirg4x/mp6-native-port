"""Run diffuse GI and physical material resolves on a GPU. Optional wgpu==0.32.0."""
from pathlib import Path
import re
import sys
import unittest

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "build/ao-gpu-test-deps"))
try:
    import wgpu
except ImportError:
    wgpu = None


def resolve(linear):
    peak = max(linear)
    compressed = peak if peak <= 0.64 else 1 - 0.36 ** 2 / (peak - 0.28)
    return list(np.sqrt(np.array(linear) * (compressed / peak if peak else 1.0)))


def resolve_shader():
    header = (ROOT / "src/gx/mp6_raytracing_shader.hpp").read_text(encoding="utf-8")
    header += (ROOT / "third_party/aurora/include/aurora/gx_fog.h").read_text(encoding="utf-8")
    blocks = ("kComposite", "kCompositeReceiverDepth", "kVisibilityFilter", "kPlainComposite",
              "kProjectedReceiverCoverage", "kFogWeight", "kLightingComposite")
    parts = [re.search(rf'constexpr char {key}\[\] = R"wgsl\((.*?)\)wgsl";', header, re.S)[1] for key in blocks]
    return "\n".join(parts) + """
@group(0) @binding(7) var<storage, read_write> output: array<vec4f>;
@compute @workgroup_size(1)
fn probe(@builtin(global_invocation_id) gid: vec3u) {
    let at = vec2i(gid.xy);
    if ((camera.flags & 0x100u) != 0u) {
        output[gid.y * 9u + gid.x] = apply_lighting(at, load_composite_receiver(at), 1.0);
        return;
    }
    let bits = textureLoad(receiverLighting, at, 0).a;
    if (bits == 0x4001u) {
        let direct = vec3f(textureLoad(receiverLighting, at, 0).rgb) / 255.0;
        let result = filtered_direct(at, direct, unoccluded_direct(textureLoad(visibility, at, 0)));
        output[gid.y * 9u + gid.x] = vec4f(result, 1.0);
        return;
    }
    if (bits == 0x4002u) {
        let center = receiver(at);
        let v = textureLoad(visibility, at, 0).r;
        let taps = disk_values(gather_red_disk(visibility, at));
        output[gid.y * 9u + gid.x] = vec4f(filter_visibility(at, center, v, taps, 0xfffu, true),
            filter_visibility(at, center, v, taps, 0xfffu, false), 0.0, 1.0);
        return;
    }
    if ((bits & 7u) >= 6u) {
        let direct = textureLoad(receiverLighting, at, 0).rgb;
        let albedo = textureLoad(receiverMaterial, at, 0).rgb;
        let color = pbr_color(at, albedo, direct, bits, 0.5);
        output[gid.y * 9u + gid.x] = vec4f(color, f32(receiver_role(bits)));
        return;
    }
    var light = vec3f(0.0);
    if ((bits & 0x8000u) != 0u) { light = filtered_bounce(at, bits); }
    let color = shaded_albedo(textureLoad(receiverMaterial, at, 0).rgb, vec3f(0.6, 0.25, 0.9), bits, light);
    output[gid.y * 9u + gid.x] = vec4f(color, light.r);
}
"""


@unittest.skipUnless(wgpu, "optional wgpu package")
class DiffuseResolve(unittest.TestCase):
    def make_probe(self, flags=0):
        adapter = wgpu.gpu.request_adapter_sync(power_preference="high-performance")
        if not adapter:
            self.skipTest("no WebGPU adapter")
        device = adapter.request_device_sync()
        module = device.create_shader_module(code=resolve_shader())
        pipeline = device.create_compute_pipeline(layout="auto", compute={"module": module, "entry_point": "probe"})
        params = np.zeros(32, dtype="<f4")
        params[:4] = [0, 0, 9, 9]
        params[4:8] = [0.25, 0.25, 0, 0]
        params[8:11] = [0, 0, 1]
        params.view("<u4")[11] = flags
        params[12] = 1
        params.view("<i4")[28:32] = [1, 1, 8, 8]
        uniform = device.create_buffer_with_data(data=params, usage=wgpu.BufferUsage.UNIFORM)
        output = device.create_buffer(size=9 * 9 * 16, usage=wgpu.BufferUsage.STORAGE | wgpu.BufferUsage.COPY_SRC)
        sampler = device.create_sampler()
        foreground = np.zeros((9, 9, 4), dtype=np.uint8)
        visibility = np.zeros_like(foreground)
        depth = np.full((9, 9, 1), 0.5, dtype="<f2")
        material = np.full_like(foreground, 255)
        light = np.zeros((9, 9, 4), dtype="<u2")

        def texture(pixels, fmt):
            tex = device.create_texture(size=(9, 9, 1), format=fmt,
                                        usage=wgpu.TextureUsage.TEXTURE_BINDING | wgpu.TextureUsage.COPY_DST)
            device.queue.write_texture({"texture": tex}, pixels, {"bytes_per_row": pixels.strides[0]}, (9, 9, 1))
            return tex.create_view()

        def read():
            resources = [texture(visibility, "rgba8unorm"), texture(foreground, "rgba8unorm"),
                         texture(depth, "r16float"), {"buffer": uniform},
                         texture(material, "rgba8unorm"), texture(light, "rgba16uint"), sampler, {"buffer": output}]
            group = device.create_bind_group(layout=pipeline.get_bind_group_layout(0),
                                             entries=[{"binding": i, "resource": r}
                                                      for i, r in enumerate(resources)])
            encoder = device.create_command_encoder()
            call = encoder.begin_compute_pass()
            call.set_pipeline(pipeline)
            call.set_bind_group(0, group)
            call.dispatch_workgroups(9, 9)
            call.end()
            device.queue.submit([encoder.finish()])
            return np.frombuffer(device.queue.read_buffer(output), dtype="<f4").reshape(9, 9, 4)

        return material, light, visibility, depth, foreground, read

    def test_spectator_detail_over_relit_face(self):
        # The same dark detail must blend once, with or without an underlying AO marker.
        for marker, flags in ((0, 64), (64, 64 | 128), (0, 0)):
            material, light, visibility, _, foreground, read = self.make_probe(flags=0x100 | flags)
            material[:] = [153, 80, 42, 254]
            material[5, :, 3] = 255  # World geometry in the same camera must keep its raster layer.
            for x, alpha in enumerate((0, 64, 142, 220, 255), 2):
                grey = round(24 * alpha / 255)
                foreground[:, x] = [grey, grey, grey, round(marker + (255 - marker) * alpha / 255)]
            # A depth mismatch can leave a hole in the AO marker under
            # the detail. This darker texel still covers a lit face.
            foreground[3, 4] = [0, 0, 0, 17]
            for role, gain in ((1, 0.6), (6, 0.75)):
                light[:] = [153, 153, 153, role]
                visibility[:, :, 3] = 255 if role == 1 else 0
                result = read()
                face = material[4, 4, :3] * (gain / 255)
                np.testing.assert_allclose(result[4, 2], [*face, 0], atol=2e-6)
                edge = [*(face * (238 / 255)), 0] if flags else [0, 0, 0, 1]
                np.testing.assert_allclose(result[3, 4], edge, atol=2e-6)
                for x in (3, 4, 5):
                    cover = foreground[4, x]
                    through = (255 - int(cover[3])) / (255 - marker)
                    color = face * through + cover[:3] / 255
                    expected = [*color, 0] if flags else [0, 0, 0, 1]
                    np.testing.assert_allclose(result[4, x], expected, atol=2e-6)
                    np.testing.assert_array_equal(result[5, x], [0, 0, 0, 1])
                np.testing.assert_array_equal(result[4, 6], [0, 0, 0, 1])

    def test_contact_uses_shadow_evidence_without_ao(self):
        material, light, visibility, depth, foreground, read = self.make_probe(flags=1)
        visibility[:] = [255, 255, 255, 254]
        light[:] = [255, 255, 255, 0x4001]
        depth[4, 5] = 0.75
        np.testing.assert_allclose(read()[4, 4], [1, 1, 1, 1], atol=2e-6)
        # A dark object on a different surface cannot project its color onto the floor.
        light[4, 5, :3] = 0
        self.assertGreater(read()[4, 4, 0], 0.999)
        light[4, 5, :3] = 255
        light[:, :4, :3] = 0
        edge = read()[4, 4, 0]
        depth[4, 5] = 0.5
        flat = read()[4, 4, 0]
        self.assertLess(edge, flat - 0.08)
        light[4, 4, :3] = 0
        blurred = read()[4, 4, 0]
        depth[4, 5] = 0.75
        self.assertLess(read()[4, 4, 0], blurred * 0.6)
        light[:, :, 3] = 0x4002
        visibility[:, :, 0] = light[:, :, 0]
        shadow, ambient = read()[4, 4, :2]
        self.assertLess(shadow, ambient * 0.6)
        # No geometric break means the scalar AO and shadow filters still agree.
        depth[4, 5] = 0.5
        shadow, ambient = read()[4, 4, :2]
        self.assertAlmostEqual(shadow, ambient, places=6)

    def test_bounce_is_filtered_only_on_the_same_visible_surface(self):
        material, light, visibility, depth, foreground, read = self.make_probe()
        # An incident 0.8 (encoded) is 0.64 in linear units. The combined
        # red peaks at 1.0. All channels retain their ratios through the shoulder.
        red = 0x8001 | (12 << 3)
        black = 0x8001
        light[:, :, 3] = red
        np.testing.assert_allclose(read()[4, 4], resolve([1, 0.25**2, 0.9**2]) + [0.64], atol=2e-6)
        # GX doubles the product, even with GI disabled. Applying the
        # clamp before multiplying by the texture would under-light red.
        material[:, :, 0] = 128
        light[:, :, 3] = 5
        np.testing.assert_allclose(read()[4, 4], [1.2 * 128 / 255, 0.5, 1, 0], atol=2e-6)
        light[:, :, 3] = red | 4
        expected = resolve([(128/255)**2 * (1.2**2 + 0.64), 0.5**2, 1.8**2])
        np.testing.assert_allclose(read()[4, 4], expected + [0.64], atol=2e-6)
        # Both paint samples formerly clipped to pure white under a strong bounce.
        light[:, :, 3] = 0xfffd
        material[:, :, :3] = [235, 200, 177]
        paint = read()[4, 4, :3]
        material[:, :, 0] = 215
        shade = read()[4, 4, :3]
        self.assertLess(max(paint), 1.0)
        self.assertGreater(max(paint) - min(paint), 0.1)
        self.assertGreater(paint[0] - shade[0], 0.02)
        material[:, :, :3] = [128, 255, 255]
        light[:, :, 3] = 4
        np.testing.assert_allclose(read()[4, 4], [0.6 * 128 / 255, 0.25, 0.9, 0], atol=2e-6)
        material[:, :, 0] = 255
        light[:, :, 3] = black
        light[4, 5, 3] = red | 4
        scaled_tap = read()[4, 4, 3]
        light[4, 5, 3] = red
        self.assertEqual(scaled_tap, read()[4, 4, 3], "GX scale does not change the bounce filter weight")
        self.assertGreater(read()[4, 4, 3], 0.025, "a valid black sample counts and can receive neighboring light")
        depth[4, 5] = 0.125
        self.assertEqual(read()[4, 4, 3], 0, "no light across a depth discontinuity")
        depth[4, 5] = 0.5
        foreground[4, 5, 3] = 255
        self.assertEqual(read()[4, 4, 3], 0, "a covered surface is not a filter source")
        foreground[4, 5, 3] = 0
        light[4, 5, 3] = 4
        light[:, 0, 3] = red
        result = read()
        self.assertEqual(result[4, 4, 3], 0, "a gameplay projector is never a filter source")
        self.assertEqual(result[4, 1, 3], 0, "no light crosses a split-screen seam")

        # Even a completely black dielectric has a white surface reflection.
        # The blue visibility byte contains AO, and the blue lobe is in alpha.
        material[:, :, :3] = 0
        visibility[:] = [51, 102, 255, 153]
        light[:, :, 3] = 6
        np.testing.assert_allclose(read()[4, 4], [0.2, 0.4, 0.6, 1], atol=2e-6)
        visibility[:, :, 2] = 0
        np.testing.assert_allclose(read()[4, 4], [0.2, 0.4, 0.6, 1], atol=2e-6)
        # Base light, ambient and diffuse bounce are independent linear
        # energies. The composite applies the high-resolution texture once.
        material[:, :, :3] = [0, 102, 51]
        light[:, :, :3] = (102 << 8) | 153
        d = 0.36 / (1 - 0.36)
        for marker in (0, 0x8000):
            light[:, :, 3] = marker | 6 | (9 << 7)
            np.testing.assert_allclose(read()[4, 4], [0.2, np.sqrt(0.16 * (d + 0.08 + 0.36) + 0.16),
                                                      np.sqrt(0.04 * (d + 0.08) + 0.36), 1], atol=2e-6)
        # A conductor tints even a bright reflection. No over-range value
        # can wrap around, and unrelated light cannot enter its neighborhood.
        visibility[:] = 0
        light[:, :, :3] = 0
        light[:, :, 3] = 7
        light[4, 4, :3] = 254
        d = 254**2 / (255**2 - 254**2)
        np.testing.assert_allclose(read()[4, 4], resolve([0, 0.16*d, 0.04*d]) + [1], atol=2e-6)
        light[4, 4, :3] = 0
        for role in (1, 4, 5, 6, 0x8007):
            light[4, 5, 3] = role | (15 << 7)
            np.testing.assert_allclose(read()[4, 4], [0, 0, 0, 1], atol=2e-6)
        light[4, 5, 3] = 7 | (15 << 7)
        self.assertGreater(read()[4, 4, 1], 0.05)
        depth[4, 5] = 0.125
        self.assertEqual(read()[4, 4, 1], 0, "no glossy color across a depth break")
        depth[4, 5] = 0.5
        foreground[4, 5, 3] = 255
        self.assertEqual(read()[4, 4, 1], 0, "foreground never becomes a reflection source")


if __name__ == "__main__":
    unittest.main()
