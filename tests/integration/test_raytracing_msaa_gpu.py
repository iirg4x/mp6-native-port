"""Test receiver ownership and the production sample mask on a 4x render target.

Optional dependency: pip install --target build/ao-gpu-test-deps wgpu==0.32.0
Run directly to use the available GPU.
"""
from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "build/ao-gpu-test-deps"))
try:
    import wgpu
except ImportError:
    wgpu = None


def coverage_functions():
    header = (ROOT / "src/gx/mp6_raytracing_shader.hpp").read_text(encoding="utf-8")
    parts = []
    for name in ("kFullscreenVertex", "kCompositeVertex", "kSampleCoverage", "kMaskedComposite"):
        match = re.search(rf'constexpr\s+char\s+{name}\s*\[\s*\]\s*=\s*R"wgsl\((.*?)\)wgsl";', header, re.S)
        if not match:
            raise AssertionError(f"Missing WGSL source for {name}")
        parts.append(match[1])
    # Supply alternating material types to the production early rejection
    # code without requiring the full game's lighting textures.
    parts.append("""
struct CompositeReceiver { material: vec4f, cover: vec4f, lighting: vec4u }
fn load_composite_receiver(at: vec2i) -> CompositeReceiver {
    let tag = select(1u, 3u, (at.x & 1) != 0);
    return CompositeReceiver(vec4f(1), vec4f(f32(at.y)), vec4u(tag));
}
fn relit_transmission(material: vec4f, cover: vec4f) -> f32 {
    // A fractional amount of visible receiver still belongs to the lit group.
    return select(0.0, 0.4, material.a > 0.0 && cover.a == 0.0);
}
""")
    receiver = re.search(r"fn lighting_receiver\(.*?\n\}", header, re.S)
    if not receiver:
        raise AssertionError("Missing lighting receiver selection")
    parts.append(receiver[0])
    return "\n".join(parts)


def patterns():
    # Two adjacent faces of a sphere, an actual step and a partial sky.
    # The high bit marks additional coverage available to a convex owner.
    yield "round", (0.5, 0.503, 0.505, 0.509), 129
    yield "step", (0.5, 0.508, 0.50001, 0.50801), 5
    yield "one front", (0.5, 0.508, 0.50801, 0.50799), 1
    yield "three front", (0.5, 0.50001, 0.49999, 0.508), 7
    yield "sky rim", (0.5, 0.503, 0.505, 1.0), 1
    yield "flat", (0.5,) * 4, 15
    # D3D12 standard positions in sixteenths of a pixel relative to the center.
    offsets = ((-2, -6), (6, -2), (-6, 2), (2, 6))
    for name, dx, dy in (("horizontal", 0.015, 0), ("oblique", -0.008, 0.021),
                         ("steep rising", 0.04, 0.16), ("steep falling", -0.04, -0.16)):
        yield name, tuple(0.5 + (x * dx + y * dy) / 16 for x, y in offsets), 15
    # All nontrivial subsets containing sample 0. Include two equal pairs
    # that also satisfy d0+d3 == d1+d2, a false positive for a plane test.
    for mask in range(1, 15, 2):
        for label, a, b in (("near", 0.25, 0.75), ("far", 0.75, 0.25), ("sky", 0.25, 1.0)):
            yield f"{label}-{mask:04b}", tuple(a if mask & (1 << i) else b for i in range(4)), mask
    # The scanner rim crosses nearly parallel surfaces with a common slope.
    yield "scanner rim", (0.5, 0.534, 0.500065, 0.534065), 0b0101
    yield "all distinct", (0.2, 0.8, 0.35, 0.55), 1
    yield "clear", (1.0,) * 4, 0
    yield "clear at sample zero", (1.0, 0.3, 0.3, 0.3), 0


HARNESS = """
@fragment fn classify(@builtin(position) pixel: vec4f) -> @location(0) u32 {
    let z = array(PATTERNS)[u32(pixel.x)];
    let reverse = pixel.y > 1.0;
    let depths = select(z, vec4f(1.0)-z, reverse);
    let clear = select(1.0, 0.0, reverse);
    return convex_coverage(depths, clear, matching_samples(depths, clear));
}
// A distinct channel per sample makes even equal-popcount permutations observable.
@fragment fn seed(@builtin(sample_index) i: u32) -> @location(0) vec4f {
    // FXC rejects a dynamic component write on some Direct3D adapters.
    return select(vec4f(0.0), vec4f(1.0), vec4u(i) == vec4u(0u, 1u, 2u, 3u));
}
fn repaint_result(pixel: vec4f, samples: u32) -> CompositeOutput {
    let at = vec2i(pixel.xy);
    let receiver = lighting_receiver(at, samples);
    let lit = (at.x & 1) == 0 && at.y == 0;
    if (samples > 15u && (((samples >> 4u) == 1u) != lit || receiver.material.a != 1.0)) {
        // A receiver in the wrong group must fail the readback.
        return composite_output(at, samples, vec4f(1, 0, 1, 0));
    }
    // The reverse-Z row also opts in to the convex coverage bit.
    return composite_output(at, select(samples, samples | 128u, at.y == 1), vec4f(0, 0, 0, 0.5));
}
"""


MASKED_REPAINT = """
@fragment fn repaint(@builtin(position) pixel: vec4f,
                     @location(0) @interpolate(flat) samples: u32) -> CompositeOutput {
    return repaint_result(pixel, samples);
}
"""

# The Windows game submits raytraced composites only on D3D12. On Intel
# Vulkan, the Naga translation of a fragment sample-mask export can fail
# during pipeline creation. Consume the same production output per sample
# in that offscreen test. The other backends exercise the mask export itself.
PER_SAMPLE_REPAINT = """
@fragment fn repaint(@builtin(position) pixel: vec4f,
                     @location(0) @interpolate(flat) samples: u32,
                     @builtin(sample_index) index: u32) -> @location(0) vec4f {
    let result = repaint_result(pixel, samples);
    if ((result.samples & (1u << index)) == 0u) { discard; }
    return result.color;
}
"""


def repaint_shader(info):
    if info.get("backend_type") == "Vulkan" and info.get("vendor_id") == 0x8086:
        return HARNESS + PER_SAMPLE_REPAINT
    return HARNESS + MASKED_REPAINT


@unittest.skipUnless(wgpu, "optional wgpu package")
class RaytracingMsaa(unittest.TestCase):
    def test_repaints_only_samples_matching_the_traced_receiver(self):
        self.check_samples(first=0, count=1)

    def test_disjoint_pairs_repaint_each_matching_sample_once(self):
        self.check_samples(first=1, count=2)

    def test_lighting_groups_repaint_each_matching_sample_once(self):
        self.check_samples(first=3, count=2)

    def check_samples(self, first, count):
        cases = list(patterns())
        values = ",\n".join(f"vec4f{z}" for _, z, _ in cases)
        size = (len(cases), 2, 1)
        adapter = wgpu.gpu.request_adapter_sync(power_preference="high-performance")
        if adapter is None:
            self.skipTest("no WebGPU adapter")
        device = adapter.request_device_sync()
        harness = repaint_shader(adapter.info).replace("PATTERNS", values)
        shader = device.create_shader_module(code=coverage_functions() + "\n" + harness)
        usage = wgpu.TextureUsage
        render = usage.RENDER_ATTACHMENT
        masks = device.create_texture(size=size, format="r8uint", usage=render | usage.TEXTURE_BINDING | usage.COPY_SRC)
        msaa = device.create_texture(size=size, format="rgba8unorm", sample_count=4, usage=render)
        result = device.create_texture(size=size, format="rgba8unorm", usage=render | usage.COPY_SRC)

        def pipeline(entry, fmt="rgba8unorm", count=4):
            target = dict(format=fmt)
            if entry == "repaint":
                half = dict(operation="add", src_factor="zero", dst_factor="src-alpha")
                target["blend"] = dict(color=half, alpha=half)
            return device.create_render_pipeline(
                layout="auto", vertex=dict(module=shader, entry_point="vs_composite" if entry == "repaint" else "vs_main"),
                fragment=dict(module=shader, entry_point=entry, targets=[target]),
                multisample=dict(count=count))

        classify = pipeline("classify", "r8uint", 1)
        seed, repaint = pipeline("seed"), pipeline("repaint")
        group = device.create_bind_group(
            layout=repaint.get_bind_group_layout(0),
            entries=[dict(binding=7, resource=masks.create_view())])
        encoder = device.create_command_encoder()
        clear = dict(load_op="clear", store_op="store", clear_value=(0, 0, 0, 0))
        stage = encoder.begin_render_pass(color_attachments=[dict(view=masks.create_view(), **clear)])
        stage.set_pipeline(classify)
        stage.draw(3)
        stage.end()
        stage = encoder.begin_render_pass(color_attachments=[
            dict(view=msaa.create_view(), resolve_target=result.create_view(), **clear)])
        stage.set_pipeline(seed)
        stage.draw(3)
        stage.set_pipeline(repaint)
        stage.set_bind_group(0, group)
        stage.draw(3, count, 0, first)
        stage.end()
        device.queue.submit([encoder.finish()])

        def read(tex, stride):
            return bytes(device.queue.read_texture(dict(texture=tex), dict(bytes_per_row=stride * size[0]), size))

        bits, rgba = read(masks, 1), read(result, 4)
        for i, (name, _, expected) in enumerate(cases * 2):
            with self.subTest(pattern=name, reversed_z=i >= len(cases)):
                self.assertEqual(bits[i], expected, f"expected {expected:04b}, got {bits[i]:04b}")
                # A missed, singly shaded or doubly shaded sample contributes
                # 64, 32 or 16 in its channel after resolve.
                if i >= len(cases) and expected & 128:
                    expected = 15
                for k in range(4):
                    wanted = 32 if expected & (1 << k) else 64
                    self.assertAlmostEqual(rgba[4 * i + k], wanted, delta=1, msg=f"sample {k}")


if __name__ == "__main__":
    unittest.main()
