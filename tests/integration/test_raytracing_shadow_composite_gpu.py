"""Execute the production shadow-only blend on synthetic foreground samples.

Optional dependency: pip install --target build/ao-gpu-test-deps wgpu==0.32.0
Run directly to use the available GPU.
"""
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


def shadow_functions():
    header = (ROOT / "src/gx/mp6_raytracing_shader.hpp").read_text()
    names = ("apply_ambient", "projected_fog_tint", "can_replace_material", "relight_material",
             "fogged_shadow_character", "shadow_only_transmittance", "apply_shadow_only")
    flag = re.search(r"(?m)^const preserve_additive_light = .*?;", header)[0]
    return flag + "\n" + "\n".join(re.search(rf"(?ms)^fn {name}\(.*?^\}}", header)[0] for name in names)


@unittest.skipUnless(wgpu, "optional wgpu package")
class ShadowOnlyComposite(unittest.TestCase):
    def test_preserves_foreground_and_shades_the_visible_receiver(self):
        shade = """
struct Camera { flags: u32 };
var<private> camera: Camera;
@group(0) @binding(0) var<storage, read_write> results: array<vec4f, 12>;

fn relight_cases(flags: u32) -> vec4f {
    camera.flags = flags;
    let spark = vec3f(0.28, 0.06, 0.03);
    let ground = vec4f(1.0);
    let shoe = vec4f(0.5, 0.3, 0.2, 254.0 / 255.0);
    let marker = 64.0 / 255.0;
    return select(vec4f(0), vec4f(1), vec4<bool>(
        relight_material(ground, vec4f(spark, 0)),
        relight_material(shoe, vec4f(spark, marker)),
        relight_material(ground, vec4f(spark, marker)),
        relight_material(shoe, vec4f(spark, 0.7))));
}

fn blend(materialAlpha: f32, cover: vec4f, blocked: f32, ao: f32, decal: u32) -> vec4f {
    let base = vec3f(0.62, 0.42, 0.22);
    let tint = vec3f(0.12, 0.24, 0.36);
    let material = vec4f(tint, materialAlpha);
    let lighting = vec4u(1, decal, 0, 2);
    let transmittance = shadow_only_transmittance(material, lighting, cover);
    // Character coverage is an AO marker. It did not blend over the scene.
    let character = materialAlpha == 254.0 / 255.0 || materialAlpha == 193.0 / 255.0;
    let raster = cover.rgb + base * select(1.0 - cover.a, 1.0, character);
    let ambient = apply_ambient(cover, ao);
    var composite = ambient;
    if (transmittance > 0.0 && blocked > 0.0) {
        composite = apply_shadow_only(cover.rgb, ambient, transmittance, tint, blocked);
    }
    return vec4f(composite.rgb + raster * composite.a, transmittance);
}

@compute @workgroup_size(1)
fn test_blends() {
    results[0] = blend(1.0, vec4f(0.28, 0.06, 0.03, 0.4), 0.5, 0.2, 0);
    results[1] = blend(192.0 / 255.0, vec4f(0.28, 0.06, 0.03, 0.4), 0.5, 0.2, 0);
    results[2] = blend(1.0, vec4f(0.28, 0.06, 0.03, 0.4), 0.0, 0.2, 0);
    results[3] = blend(254.0 / 255.0, vec4f(0.0, 0.0, 0.0, 64.0 / 255.0), 0.5, 0.2, 0);
    results[4] = blend(193.0 / 255.0, vec4f(0.0, 0.0, 0.0, 64.0 / 255.0), 0.5, 0.2, 0);
    results[5] = blend(1.0, vec4f(0.28, 0.06, 0.03, 1.0), 0.5, 0.2, 0);
    results[6] = blend(1.0, vec4f(0.28, 0.06, 0.03, 0.0), 0.5, 0.2, 0);
    results[7] = blend(1.0, vec4f(0.28, 0.06, 0.03, 0.4), 0.5, 0.2, 1);
    results[8] = relight_cases(1u);
    results[9] = relight_cases(3u);
    // A tagged character with no AO mask and a black overlay of the
    // same opacity as the mask must give different shadow transmission.
    results[10] = blend(254.0 / 255.0, vec4f(0.0), 0.5, 1.0, 0);
    results[11] = blend(1.0, vec4f(0.0, 0.0, 0.0, 64.0 / 255.0), 0.5, 1.0, 0);
}
"""
        adapter = wgpu.gpu.request_adapter_sync(power_preference="high-performance")
        if adapter is None:
            self.skipTest("no WebGPU adapter")
        device = adapter.request_device_sync()
        shader = device.create_shader_module(code=shadow_functions() + "\n" + shade)
        pipeline = device.create_compute_pipeline(layout="auto",
                                                  compute={"module": shader, "entry_point": "test_blends"})
        output = device.create_buffer(size=12 * 16, usage=wgpu.BufferUsage.STORAGE | wgpu.BufferUsage.COPY_SRC)
        bindings = device.create_bind_group(layout=pipeline.get_bind_group_layout(0),
                                            entries=[{"binding": 0, "resource": {"buffer": output}}])
        commands = device.create_command_encoder()
        compute = commands.begin_compute_pass()
        compute.set_pipeline(pipeline)
        compute.set_bind_group(0, bindings)
        compute.dispatch_workgroups(1)
        compute.end()
        device.queue.submit([commands.finish()])
        actual = np.frombuffer(device.queue.read_buffer(output), dtype="<f4").reshape(12, 4)

        base = np.array([0.62, 0.42, 0.22])
        tint = np.array([0.12, 0.24, 0.36])
        foreground = np.array([0.28, 0.06, 0.03])
        lit = (base + tint) / 2
        unblocked = foreground + 0.6 * base
        additive_with_ao = foreground + lit * (0.659 + 0.2 * (1 - 0.659))
        visible = 1 - 64 / 255
        expected = [
            [*(foreground + 0.6 * lit), 0.6],
            [*(foreground + 0.6 * lit), 0.6],
            [*unblocked, 0.6],
            [*lit, 1.0],
            [*lit, 1.0],
            [*foreground, 0.0],
            [*additive_with_ao, 1.0],
            [*unblocked, 0.0],
            [0, 0, 0, 0],
            [1, 1, 0, 0],
            [*lit, 1.0],
            [*(lit * visible), visible],
        ]
        np.testing.assert_allclose(actual, expected, rtol=0, atol=2e-6)


if __name__ == "__main__":
    unittest.main()
