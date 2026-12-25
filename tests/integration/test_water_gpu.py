"""Offscreen regression tests for the native water fragment shader.

Use the optional wgpu / numpy dependencies of test_ao_gpu.py. No game,
disc, saves or display window are required.
"""
from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "build/ao-gpu-test-deps"))
import numpy as np
import wgpu

W = 96
H = 64
# Compiling with and without a bank changes which multiply-adds can
# fuse on some drivers. Use the disabled-shader tolerance, below one
# thousandth of an 8-bit display step, only for cross-pipeline RGB.
PIPELINE_ATOL = 1e-6
SOURCE = ROOT / "third_party/aurora/lib/gx/water.hpp"
SHADER = SOURCE.read_text(encoding="utf-8").split('R"wgsl(', 1)[1].split(')wgsl"', 1)[0]

# Each pixel is a point on a test plane. Supply the same uniform entries
# read by the GX shader, with room for the largest set of contacts.
PRELUDE = """
struct Params {
    eye: vec4f,
    surface: vec4f,
    origin: vec4f,
    contacts: array<vec4f, 53>,
}
@group(0) @binding(0) var<uniform> ubuf: Params;
@group(0) @binding(1) var waterTexture: texture_2d<f32>;
@group(0) @binding(2) var waterSampler: sampler;

fn water_contact(i: u32) -> vec4f { return ubuf.contacts[i]; }

@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    let pos = array<vec2f,3>(vec2f(-1.,-1.), vec2f(3.,-1.), vec2f(-1.,3.));
    return vec4f(pos[i], 0., 1.);
}
@fragment fn fs(@builtin(position) px: vec4f) -> @location(0) vec4f {
    var p = ubuf.origin.xyz + vec3f(px.x, 0., px.y) * 6.;
    if (ubuf.origin.w < 0.) {
        // Turn the test plane down the face of a waterfall.
        p = ubuf.origin.xyz + vec3f(px.x, -px.y, 0.) * 6.;
    }
    if (waterProfile == WATER_BROOK) {
        // Sample the same camera rays on a layer above the base pond.
        p = mix(vec3f(p.x,-510.,p.z), ubuf.eye.xyz, ubuf.origin.y / (ubuf.eye.y + 510.));
    }
    let fallback = vec4f(select(3.,ubuf.origin.w,waterProfile == WATER_BAY || waterProfile == WATER_FLUME),.54,.44,.28);
    return water_fragment(vec4f(.32,.54,.68,.72), p, ubuf.eye, ubuf.surface, fallback);
}
"""


class WaterTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        adapter = wgpu.gpu.request_adapter_sync(power_preference="high-performance")
        print("Water GPU:", adapter.info["device"])
        d = cls.device = adapter.request_device_sync()
        cls.buffer = d.create_buffer(size=(12 + 53 * 4) * 4,
                                     usage=wgpu.BufferUsage.UNIFORM | wgpu.BufferUsage.COPY_DST)
        # A fixed, non-flat input exercises all four filtered channels.
        tex = d.create_texture(size=(128, 128, 1), format="rgba8unorm",
                               usage=wgpu.TextureUsage.TEXTURE_BINDING | wgpu.TextureUsage.COPY_DST)
        data = np.random.default_rng(16).integers(15, 241, (128, 128, 4), dtype=np.uint8)
        d.queue.write_texture(dict(texture=tex), data, dict(bytes_per_row=512), (128, 128, 1))
        cls.field = tex.create_view()
        def field(distance, tint=(160, 121, 78)):
            h, w = distance.shape
            tex = d.create_texture(size=(w, h, 1), format="rgba8unorm",
                                   usage=wgpu.TextureUsage.TEXTURE_BINDING | wgpu.TextureUsage.COPY_DST)
            packed = np.empty((h, w, 4), np.uint8)
            packed[:, :, 0] = distance
            packed[:, :, 1:] = tint
            d.queue.write_texture(dict(texture=tex), packed, dict(bytes_per_row=4*w), (w, h, 1))
            return tex.create_view()

        # A straight quay at x = 0. Match the linearly filtered RGBA8 field
        # used by the native game, including the half-texel sample offset.
        coast = np.tile(np.minimum(255, np.abs(np.arange(128) - 63.5) * 8), (4, 1)).astype(np.uint8)
        cls.bank = field(coast)
        cls.moss = field(coast, (65, 151, 76))
        # Four immersed cross sections. Move each hull in opposite
        # corners of the water, leaving the fixed reef quadrants clear.
        z, x = np.indices((128, 128))
        dx, dz = x % 64 - 31.5, z % 64 - 31.5
        layer = x // 64 + 2 * (z // 64)
        hull = np.maximum(np.abs(np.abs(dx) - (12 + layer * 2)), np.maximum(0, np.abs(dz) - 12))
        coast = np.where(dx * dz < 0, np.minimum(hull * 8, 255), 255).astype(np.uint8)
        cls.basin = field(coast)
        # One stationary wall and a continuous sloping bed. Height changes
        # by a quarter unit per intensity step on the right half.
        tide = np.full((4, 128), 255, np.uint8)
        tide[:, :64] = np.minimum(255, np.abs(np.arange(64) - 6.5) * 8)
        tide[:, 64:] = np.arange(64) * 4
        cls.beach = field(tide, (219, 192, 126))
        cls.linear = d.create_sampler(mag_filter="linear", min_filter="linear")
        cls.sampler = d.create_sampler(address_mode_u="repeat", address_mode_v="repeat",
                                       mag_filter="linear", min_filter="linear")
        cls.target = d.create_texture(size=(W, H, 1), format="rgba32float",
                                      usage=wgpu.TextureUsage.RENDER_ATTACHMENT | wgpu.TextureUsage.COPY_SRC)
        cls.materials = {}

    def render(self, profile, time=1., *, origin=(-288., 0., -192., 1.), night=0.,
               strength=1., hull=None, dt=0., barrels=(), rgba=False, rider=None, pad=None, track_u=.5,
               bank=False, raft=None, course=None, scroll=None, wrecks=None, full_search=False, bay_flow=None):
        d = self.device
        key = profile, bank
        if key not in self.materials:
            constants = f"const waterProfile = {profile}u;\n"
            prelude = PRELUDE
            if bank:
                constants += """@group(0) @binding(3) var field: texture_2d<f32>;
@group(0) @binding(4) var linearFilter: sampler;
"""
                prelude = prelude.replace('surface, fallback);', 'surface, water_bank(field, linearFilter, p, ubuf.eye, ubuf.surface.z, ubuf.contacts[52]));')
            module = d.create_shader_module(code=constants + prelude + SHADER)
            pipeline = d.create_render_pipeline(
                layout="auto", vertex=dict(module=module, entry_point="vs"),
                fragment=dict(module=module, entry_point="fs", targets=[dict(format="rgba32float")]))
            bindings = [dict(binding=0, resource=dict(buffer=self.buffer)),
                        dict(binding=1, resource=self.field), dict(binding=2, resource=self.sampler)]
            if bank:
                field = {7: self.basin, 19: self.beach}.get(profile, self.bank)
                if bank == "moss":
                    field = self.moss
                bindings.extend([dict(binding=3, resource=field), dict(binding=4, resource=self.linear)])
            group = d.create_bind_group(layout=pipeline.get_bind_group_layout(0), entries=bindings)
            self.materials[key] = pipeline, group
        pipeline, group = self.materials[key]
        values = np.zeros(12 + 53 * 4, dtype=np.float32)
        values[:12] = (20., 800., 920., time, strength, 1., time - dt / 60., night, *origin)
        if profile == 17:
            values[5], values[11] = 159., track_u
        if profile == 20:
            values[12:16] = (.96, -.28, 460., -1630.)
        if rider is not None:
            values[12:16], values[24], values[27] = rider, 0., 1.
        if wrecks is not None:
            values[12:16] = wrecks
        if pad is not None:
            values[12:16], values[16:20] = pad
        if hull is not None:
            values[12:16], values[28:32] = hull
        if bay_flow is not None:
            values[20:24] = bay_flow
        if bank:
            values[-4:] = (0., 0., 1. / 768., (255. / 8.) * 6. / 36.)
        if raft is not None:
            values[12:16], values[60:64] = raft
        if course is not None:
            values[16:18] = course
        if scroll is not None:
            values[32:34] = scroll
        for x, z in barrels:
            col, row = int(x // 138) + 4, int(z // 138) + 4
            index = (row // 2) * 16 + (col // 2) * 4 + (row % 2) * 2 + col % 2
            values[12 + index] = (x + 1024) * 2 + (z + 1024) * 8192
        if profile == 2:
            tiles = values[76:220].reshape(6, 6, 4)
            for row, col in np.ndindex(6, 6):
                # Exhaustive circle vs. box oracle, independent of CPU bin bounds.
                nearby = []
                for x, z in barrels:
                    dx = max(0., abs(x - (col - 2.5) * 184) - 92)
                    dz = max(0., abs(z - (row - 2.5) * 184) - 92)
                    if dx * dx + dz * dz < 106 ** 2:
                        nearby.append((x + 1024) * 2 + (z + 1024) * 8192)
                if full_search or len(nearby) > 4:
                    tiles[row, col, 0] = -1
                else:
                    tiles[row, col, :len(nearby)] = nearby
        d.queue.write_buffer(self.buffer, 0, values)
        enc = d.create_command_encoder()
        p = enc.begin_render_pass(color_attachments=[dict(view=self.target.create_view(),
                                  load_op="clear", store_op="store", clear_value=(0, 0, 0, 0))])
        p.set_pipeline(pipeline)
        p.set_bind_group(0, group)
        p.draw(3)
        p.end()
        d.queue.submit([enc.finish()])
        data = d.queue.read_texture(dict(texture=self.target), dict(bytes_per_row=W * 16), (W, H, 1))
        image = np.frombuffer(data, np.float32).reshape(H, W, 4)
        return (image if rgba else image[:, :, :3]).copy()

    def test_profiles_and_clock_wrap(self):
        header = ROOT / "third_party/aurora/include/aurora/gx_water.h"
        ids = dict(re.findall(r"MP6_(WATER_\w+) = (\d+),", header.read_text(encoding="utf-8")))
        ids.pop("WATER_NONE")
        self.assertEqual(ids, dict(re.findall(r"const (WATER_\w+) = (\d+)u;", SHADER)))
        for profile in map(int, ids.values()):
            with self.subTest(profile=profile):
                a = self.render(profile, rgba=True)
                self.assertTrue(np.all((0 <= a) & (a <= 1)))
                for night in (0., 1.):
                    disabled = self.render(profile, strength=0., night=night, rgba=True)
                    np.testing.assert_allclose(disabled - (.32, .54, .68, .72), 0, atol=1e-6)
                # Castaway Bay advances from its own flow offsets, not a free-running clock.
                flow = (-.3, -.275, -.6, -.55) if profile == 9 else None
                b = self.render(profile, 1. + 1 / 120., rgba=True, bay_flow=flow)
                self.assertGreater(np.abs(b - a).mean(), 1e-5)
                # A jump of exactly one clock cycle must be invisible.
                self.assertLess(np.abs(self.render(profile, 1025., rgba=True) - a).mean(), .001)

    def test_bay_uses_board_flow_and_signed_replay(self):
        # A paused board has fixed UVs even when a different view changes
        # its presentation clock. Three pixels right, two pixels downstream
        # correspond to native offsets of -18 and -12 world units.
        a = self.render(9, 1., rgba=True)
        np.testing.assert_array_equal(a, self.render(9, 30., rgba=True))
        b = self.render(9, 1.5, bay_flow=(-18., -12., -.6, -.4), rgba=True)
        aligned = np.roll(b, (-2, -3), axis=(0, 1))
        reverse = np.roll(b, (2, 3), axis=(0, 1))
        error = lambda image: np.abs(a - image)[8:-8, 8:-8].mean()
        self.assertLess(error(aligned), .8 * min(error(b), error(reverse)))
        for fraction in (-.5, .5):
            replay = self.render(9, bay_flow=(-18., -12., -.6, -.4), dt=fraction, rgba=True)
            exact = self.render(9, bay_flow=(-18. - .6 * fraction, -12. - .4 * fraction, 0., 0.), rgba=True)
            self.assertLess(np.abs(exact - replay).mean(), 1e-6)
            np.testing.assert_array_equal(a[:, :, 3], replay[:, :, 3])

    def test_current_follows_the_channel(self):
        # Each pixel spans six world units. Compare the next pattern with
        # the previous one shifted downstream, upstream, and held still.
        for profile, origin, ticks, axis, step in (
            (4, (-288., 0., -1660., 1.), 3, 0, 4),       # Daft Rafts, +Z
            (5, (-6110., 0., 18900., 1.), 2, 0, -6),     # Cave, -Z
            (6, (-6210., 0., 16030., 1.), 2, 0, -6),     # Rapids before the bend
            (6, (-1200., 0., -7720., 1.), 2, 1, 6),      # After the bend, +X
            (21, (-6210., 0., 16030., 1.), 2, 0, -6),    # Foam on the same path
            (21, (-1200., 0., -7720., 1.), 2, 1, 6),
            (7, (-1288., 0., -192., 1.), 6, 0, -3),      # West side of the whirlpool
            (7, (712., 0., -192., 1.), 6, 0, 3),         # East side turns the other way
            (11, (-288., -1198., -3700., 1.), 8, 0, 4),  # Gulch, +Z
        ):
            with self.subTest(profile=profile, origin=origin):
                a = self.render(profile, origin=origin, rgba=True)
                b = self.render(profile, 1. + ticks / 60., origin=origin, rgba=True)

                def error(offset):
                    aligned = np.roll(b, -offset, axis=axis)
                    return np.abs(a - aligned)[10:-10, 10:-10].mean()

                self.assertLess(error(step), .8 * min(error(0), error(-step)))

    def test_foam_accelerates_down_the_drop(self):
        # Compare two frames at different heights on the same vertical face.
        for profile, x, z, levels in (
            (4, -288., 440., (-110., -720.)),
            (20, -950., -5390., (270., -610.)),
            (11, -800., -2300., (-1240.,)),
            (23, -1904., -3650., (-814.,)),
        ):
            previous = 0
            for y in levels:
                with self.subTest(profile=profile, height=y):
                    origin = x, y, z, -1.
                    start = self.render(profile, origin=origin)
                    end = self.render(profile, 1. + 2 / 60., origin=origin)
                    errors = [np.abs(start[16:48] - end[16 + i:48 + i]).mean()
                              for i in range(-12, 13)]
                    step = int(np.argmin(errors)) - 12
                    self.assertGreater(step, previous)
                    self.assertLess(min(errors), errors[12] * .75)
                    previous = step

    def test_falling_water_is_aerated(self):
        river = self.render(4, origin=(-288., 0., -1660., 1.))
        for profile, origin in ((4, (-288., -100., 440., -1.)),
                                (20, (-1000., 250., -3890., -1.)),
                                (11, (-800., -1240., -2300., -1.))):
            with self.subTest(profile=profile):
                sheet = self.render(profile, origin=origin)
                tint = sheet.mean(axis=(0, 1))
                self.assertGreater(tint.min(), river.mean() + .23)
                self.assertLess(np.ptp(tint), .09)
                self.assertGreater(sheet.mean(axis=2).std(), .02)
                self.assertLess(self.render(profile, origin=origin, night=1.).mean(), sheet.mean())

    def test_foam_overlay_softens_at_the_rocks(self):
        overlay = self.render(21, bank=True, rgba=True)
        np.testing.assert_allclose(overlay[:, :, :3] - (.32, .54, .68), 0, atol=1e-6)
        water = overlay[:, :16, 3]
        edge = overlay[:, 45:51, 3]
        self.assertGreater(edge.std(), .035)
        self.assertLess(edge.mean(), water.mean() * .7)

    def test_clear_slide(self):
        # The translucent strips can only *remove* coverage. They never
        # tint the track or fill the clear space between existing crests.
        for night in (0., 1.):
            spray = self.render(15, night=night, rgba=True)
            track = self.render(17, night=night, rgba=True)
            np.testing.assert_allclose(spray[:, :, :3] - (.32, .54, .68), 0., atol=1e-6)
            self.assertLessEqual(spray[:, :, 3].max(), .72)
            self.assertGreater(np.std(spray[:, :, 3]), .015)
            np.testing.assert_allclose(track[:, :, 3], .72, atol=1e-6)
            self.assertLess(np.mean(np.abs(track[:, :, :3] - (.32, .54, .68))), .10)

    def test_slide_edges_and_replay(self):
        # The atlas shares an image between floor, side walls and rail.
        for u in (.1, .343, .657, .9):
            wall = self.render(17, track_u=u, rgba=True)
            np.testing.assert_allclose(wall - (.32, .54, .68, .72), 0, atol=1e-6)
        moving = self.render(17, rider=(72., 5., 40., 2.), dt=-.5)
        still = self.render(17, rider=(52., 4., 40., 2.))
        np.testing.assert_allclose(moving, still, atol=.0001)
        self.assertGreater(np.abs(still - self.render(17)).mean(), .003)

    def test_treetop(self):
        # Cutout ripples on the water must keep their alpha and form a
        # continuous field above the deeper, continuous pond surface.
        pond = self.render(18, rgba=True)
        ripples = self.render(18, origin=(-288., 20., -192., 1.), rgba=True)
        np.testing.assert_allclose(pond[:, :, 3], .72, atol=1e-6)
        self.assertLess(np.abs(pond - ripples).mean(), .005)
        self.assertLess(self.render(18, night=1.).mean(), pond[:, :, :3].mean())
        moving = ((200., -170., 1., 0.), (12., 4., 0., 0.))
        shifted = ((194., -172., 1., 0.), moving[1])
        leaf = self.render(18, pad=moving, dt=-.5)
        np.testing.assert_allclose(leaf, self.render(18, pad=shifted), atol=.0001)
        self.assertGreater(np.abs(leaf - pond[:, :, :3]).mean(), .01)

    def test_signed_replay_and_removal(self):
        base = self.render(1)
        moving = ((30., 10., 0., 1.), (16., 0., 0., 0.))
        still = ((22., 10., 0., 1.), (0., 0., 0., 0.))
        # The aft wake depends on speed. Compare only the bow halves.
        pose = self.render(1, hull=moving, dt=-.5)
        ref = self.render(1, hull=still)
        np.testing.assert_allclose(pose[40:, 40:], ref[40:, 40:], atol=.0001)
        self.assertGreater(np.abs(pose - base).mean(), .02)
        np.testing.assert_array_equal(self.render(1), base)

    def test_barrel_cells(self):
        # Probe both sides of cell boundaries, including the outside rows.
        # The rim must be continuous around its centre, and its support
        # must end before the shader can switch to another group of cells.
        y, x = np.indices((H, W))
        r = np.hypot((x + .5) * 6 - 288, (y + .5) * 6 - 192)
        for cx, cz in ((0, 0), (137, -139), (-138, 137), (-1, -1), (499, -498)):
            with self.subTest(x=cx, z=cz):
                origin = (cx - 288., 0., cz - 192., 1.)
                empty = self.render(2, origin=origin)
                barrel = self.render(2, origin=origin, barrels=[(cx, cz)])
                diff = np.abs(barrel - empty)
                self.assertGreater(diff[(r > 57) & (r < 61)].mean(), .06)
                self.assertGreater(diff[(r > 63) & (r < 74)].mean(), .048)
                np.testing.assert_array_equal(diff[r >= 106], 0)
                np.testing.assert_array_equal(self.render(2, origin=origin), empty)

    def test_barrel_tiles_match_full_search(self):
        regular = [(x, z) for x in range(-400, 401, 200) for z in range(-400, 401, 200)]
        dense = [(x, z) for x in range(-551, 552, 138) for z in range(-551, 552, 138)]
        for centers in (regular, dense, [(-552, -552), (551.5, 551.5), (118.5, -118.5)], []):
            for offset in (-666., -289., 96., 294.):
                with self.subTest(count=len(centers), offset=offset):
                    args = dict(origin=(offset, 0., offset, 1.), barrels=centers, bank=True, rgba=True)
                    np.testing.assert_allclose(self.render(2, **args), self.render(2, full_search=True, **args),
                                               atol=PIPELINE_ATOL, rtol=0)

    def test_daylight_lagoons_match_their_draw_hooks(self):
        for profile, name, scene in ((2, 'BARRELS', 'm674Dll'), (3, 'PIER', 'm676Dll')):
            with self.subTest(scene=scene):
                patch = ROOT / 'compat' / 'decomp' / f'src__REL__{scene}__effects.c.patch'
                self.assertRegex(patch.read_text(encoding='utf-8'),
                                 rf'mp6_water_projected\(\w+, MP6_WATER_{name}, 0\)')
                np.testing.assert_array_equal(self.render(profile, night=1.), self.render(profile))
        # The harbour hook reads the active time of day.
        self.assertGreater(np.abs(self.render(1, night=1.) - self.render(1)).mean(), .01)

    def test_bank_is_local_and_follows_the_course(self):
        # The occlusion right against the quay, foamy lip, and intervening
        # stretch of darker water should all be visible in one cross section.
        for profile in (6, 10, 13, 14, 16, 18):
            with self.subTest(profile=profile):
                plain = self.render(profile, rgba=True)
                bank = self.render(profile, bank=True, rgba=True)
                np.testing.assert_array_equal(bank[:, :, 3], plain[:, :, 3])
                # The wall colour now extends past the foam, up to the
                # 32-texel coast field. Outside the field water is untouched.
                np.testing.assert_allclose(bank[:, :16], plain[:, :16], rtol=0, atol=PIPELINE_ATOL)
                self.assertGreater(np.abs(bank[:, 23:28] - plain[:, 23:28]).mean(), .009)
                green = bank[:, :, 1].mean(axis=0)
                self.assertGreater(green[50:52].mean(), green[47:49].mean() + .12)
                self.assertGreater(green[50:52].mean(), green[53:55].mean() + .05)
        # Same ripple through all the forest cutouts.
        pond = self.render(18, bank=True)
        cutout = self.render(18, bank=True, origin=(-288., 21., -192., 1.))
        # Projecting the same ray from two layers can change a filtered
        # glint by a subpixel. Bound the difference to one display code.
        np.testing.assert_allclose(pond, cutout, rtol=0., atol=1. / 255.)
        moving = self.render(6, bank=True, course=(120., 0.))
        # Match the course offset as it now also steers the river waves.
        plain = self.render(6, course=(120., 0.))
        np.testing.assert_allclose(moving[:, :36], plain[:, :36], rtol=0, atol=PIPELINE_ATOL)
        self.assertGreater(np.abs(moving[:, 63:73] - plain[:, 63:73]).mean(), .085)

    def test_material_reflection_fades_into_deeper_water(self):
        wood = self.render(14, bank=True)
        moss = self.render(14, bank="moss")
        # A change of adjacent bank material must warm the red channel,
        # while the green response goes the other way. Test outside foam.
        delta = (wood - moss).mean(axis=0)
        self.assertGreater(delta[33, 0], .055)
        self.assertLess(delta[33, 1], -.015)
        self.assertTrue(0 < delta[22, 0] < delta[29, 0] < delta[34, 0])
        np.testing.assert_allclose(delta[:16], 0., rtol=0, atol=1e-6)

    def test_split_log_has_no_box_corners(self):
        # 400-unit radius, two pivots 192 units from the cut. Point the
        # camera at a would-be corner, away from the waterfall itself.
        stopped = (0., 0., 0., 0.)
        for side in (-1., 1.):
            origin = (0., 0., -1100. + (-384. if side < 0 else 0.), 1.)
            raft = ((0., -1100. + side * 192., -400., side * 205.), stopped)
            delta = np.abs(self.render(4, origin=origin, raft=raft) - self.render(4, origin=origin))
            if side < 0:
                delta = delta[::-1]
            # Corners at x,z >= 372 are more than 120 units from the arc.
            np.testing.assert_allclose(delta[62:, 62:67], 0., rtol=0, atol=1e-6)
            self.assertGreater(delta[44:51, 44:51].mean(), .03)
            self.assertGreater(delta[4:12, 64:70].mean(), .03)

    def test_raft_contact_replays_and_disappears(self):
        header = (ROOT / "third_party/aurora/include/aurora/gx_water.h").read_text(encoding="utf-8")
        self.assertIn('#define GX2_WATER_RAFTS 12', header)
        moving = ((40., -20., 140., 88.), (12., 8., 0., 0.))
        shifted = ((34., -24., 140., 88.), (0., 0., 0., 0.))
        empty = self.render(4)
        contact = self.render(4, raft=moving, dt=-.5)
        np.testing.assert_allclose(contact, self.render(4, raft=shifted), atol=1e-4)
        self.assertGreater(np.abs(contact - empty).mean(), .05)
        np.testing.assert_array_equal(self.render(4), empty)

    def test_cave_contact_uses_relative_motion(self):
        # A moving course and a separately animated raft share a recorded
        # draw matrix. Replay by a negative half-tick, then move both at
        # the same speed and check for any drift.
        origin = (62., -10., 202., 1.)
        pose = (0., 0., 0., 1.)
        stopped = (0., 0., 0., 0.)
        velocity = (16., 12., 0., 0.)
        for profile in (5, 6):
            single = self.render(profile, origin=origin, hull=(pose, stopped))
            self.assertGreater(np.abs(single - self.render(profile, origin=origin)).mean(), .01)
            moved = self.render(profile, origin=origin, hull=(pose, velocity), dt=-.5, scroll=velocity[:2])
            np.testing.assert_allclose(moved, single, atol=1e-4)
            moved = self.render(profile, origin=origin, hull=(pose, stopped), dt=-.5, scroll=velocity[:2])
            shifted = self.render(profile, origin=origin, hull=((8., 6., 0., 1.), stopped))
            np.testing.assert_allclose(moved, shifted, atol=1e-4)

    def test_two_wrecks_touch_down_separately(self):
        plain = self.render(7)
        sky = self.render(7, bank=True, wrecks=(1200., 1200., 0., 0.))
        np.testing.assert_allclose(sky, plain, rtol=0, atol=PIPELINE_ATOL)
        first = self.render(7, bank=True, wrecks=(0., 1200., 0., 0.))
        second = self.render(7, bank=True, wrecks=(1200., 0., 0., 0.))
        np.testing.assert_allclose(first[H // 2:], plain[H // 2:], rtol=0, atol=PIPELINE_ATOL)
        np.testing.assert_allclose(second[:H // 2], plain[:H // 2], rtol=0, atol=PIPELINE_ATOL)
        for image in (first, second):
            self.assertGreater(np.abs(image - plain).mean(), .014)
        moving = self.render(7, bank=True, wrecks=(5., -5., 10., -10.), dt=-.5)
        still = self.render(7, bank=True, wrecks=(0., 0., 0., 0.))
        np.testing.assert_allclose(moving, still, atol=1e-4)
        np.testing.assert_allclose(still, first + second - plain, atol=1e-6)
        bob = self.render(7, bank=True, wrecks=(50., -50., 0., 0.))
        self.assertGreater(np.abs(bob - still).mean(), .03)

    def test_gulch_shelves(self):
        # With one straight coast in the centre of the synthetic field,
        # its projection must appear in opposite halves at the two heights.
        for height, high in ((-1630., False), (-1198., True), (-1414., None)):
            origin = (-288., height, -192., 1.)
            plain = self.render(11, origin=origin)
            shore = self.render(11, origin=origin, bank=True)
            delta = np.abs(shore - plain)
            if high is None:
                np.testing.assert_allclose(delta, 0, rtol=0, atol=PIPELINE_ATOL)
            else:
                left, right = np.hsplit(delta, 2)
                np.testing.assert_allclose(right if high else left, 0, rtol=0, atol=PIPELINE_ATOL)
                self.assertGreater((left if high else right).mean(), .03)

    def test_tide_follows_sand_and_leaves_quay_fixed(self):
        # On an east-facing beach, lowering the waterline moves the wet
        # sand to the right. Only the contact point should track the tide.
        for y, col in ((-24., 56), (-12., 44), (0., 32)):
            origin = (-288., y, -192., 1.)
            dry = self.render(19, origin=origin, rgba=True)
            surf = self.render(19, origin=origin, bank=True, rgba=True)
            np.testing.assert_array_equal(dry[:, :, 3], surf[:, :, 3])
            change = np.abs(surf[:, :, :3] - dry[:, :, :3]).mean(axis=(0, 2))
            self.assertGreater(change[col], .04)
            self.assertGreater(change[22], .04)
            self.assertLessEqual(change[76:].max(), PIPELINE_ATOL)
            if y == -24.:
                self.assertLessEqual(change[44], PIPELINE_ATOL)
            if y == 0.:
                self.assertLessEqual(change[56], PIPELINE_ATOL)

    def test_shoreline_and_night(self):
        # The first tenth of the distance field is in the bank's shadow.
        # Sample the sunlit shelf outside that band and test both transitions.
        bank = self.render(9, origin=(-288., 0., -192., .10))
        shallow = self.render(9, origin=(-288., 0., -192., .25))
        deep = self.render(9)
        self.assertGreater(shallow[:, :, 1].mean(), deep[:, :, 1].mean() + .15)
        self.assertGreater(shallow[:, :, 1].mean(), bank[:, :, 1].mean() + .05)
        self.assertLess(self.render(9, night=1.).mean(), deep.mean())


if __name__ == "__main__":
    unittest.main()
