"""Compare partial and full mobile AO redraws with the production WGSL.

Run with the same optional GPU dependencies as tests.integration.test_ao_gpu.
"""
import unittest

from tests.integration.test_ao_gpu import ROOT, Renderer, load_shader_source, np, wgpu


class TileUpdates(unittest.TestCase):
    def test_changed_depth_matches_full_redraw(self):
        for compatibility in (True, False):
            with self.subTest(compatibility=compatibility):
                self.compare_sequence(compatibility)
                self.compare_sequence(compatibility, 1, 1)

    def test_four_pixel_filters_match_scalar_visibility(self):
        for compatibility in (True, False):
            for w, h in ((341, 219), (1, 1)):
                with self.subTest(compatibility=compatibility, w=w, h=h):
                    self.compare_sequence(compatibility, w, h, grouped=True)

    def compare_sequence(self, compatibility, w=341, h=219, grouped=False):
        # Path zero always renders a full-size scalar reference.
        options = dict(compatibility=compatibility, prepared_depth=True, reduced_depth=True,
                       whole_view=grouped)
        renderer = Renderer(mobile=compatibility, prepared_depth=True, reduced_depth=True,
                            shader_source=load_shader_source(**options))
        device = renderer.device
        queue = device.queue
        source = (ROOT / "src/gx/ao_tiles_shader.hpp").read_text()
        shader = device.create_shader_module(code=source.split('R"wgsl(')[1].split(')wgsl"')[0])
        stage = wgpu.ShaderStage.COMPUTE
        layout = device.create_bind_group_layout(entries=[
            dict(binding=0, visibility=stage, buffer=dict(type="uniform")),
            dict(binding=1, visibility=stage, texture=dict(sample_type="unfilterable-float")),
            *[dict(binding=i, visibility=stage, buffer=dict(type="storage")) for i in (2, 3)],
            dict(binding=4, visibility=stage, buffer=dict(type="read-only-storage"))])
        compare = device.create_compute_pipeline(
            layout=device.create_pipeline_layout(bind_group_layouts=[layout]),
            compute=dict(module=shader, entry_point="cs_mark"))
        # Partial right/bottom tiles and the minimum depth history binding.
        columns, rows = (w + 15) // 16, (h + 15) // 16
        count = columns * rows
        bu, tu = wgpu.BufferUsage, wgpu.TextureUsage
        depth = device.create_texture(size=(w, h, 1), format="r32float", usage=tu.COPY_DST | tu.TEXTURE_BINDING)
        uniform = device.create_buffer(size=96, usage=bu.UNIFORM | bu.COPY_DST)
        previous = device.create_buffer(size=80 + count*64*16, usage=bu.STORAGE)
        buffers = [device.create_buffer(size=count*8, usage=bu.STORAGE | bu.COPY_DST | bu.COPY_SRC | bu.VERTEX)
                   for _ in range(2)]
        active = 0
        inputs = [dict(binding=0, resource=dict(buffer=uniform)), dict(binding=1, resource=depth.create_view())]
        comparisons = [device.create_bind_group(layout=layout, entries=inputs + [
            dict(binding=2, resource=dict(buffer=previous)),
            dict(binding=3, resource=dict(buffer=buffers[i])),
            dict(binding=4, resource=dict(buffer=buffers[1-i]))]) for i in range(2)]
        # A compact output texel contains four X or four Y neighbors.
        # Reconstruct both axes independently, including a partial last group.
        signals = [(w, h, 1)] * 3
        sizes = [signals, list(signals)]
        if grouped:
            sizes[1][1] = ((w + 3) // 4, h, 1)
            sizes[1][2] = (w, (h + 3) // 4, 1)
        outputs = [[device.create_texture(size=size, format="rgba16float",
                    usage=tu.RENDER_ATTACHMENT | tu.TEXTURE_BINDING | tu.COPY_SRC) for size in row]
                   for row in sizes]
        fragment = renderer.shader
        filter_layout = renderer.layouts[1]
        if grouped:
            fragment = device.create_shader_module(code=load_shader_source(**options, grouped=True))
            stage = wgpu.ShaderStage.FRAGMENT
            filter_layout = device.create_bind_group_layout(entries=[
                dict(binding=0, visibility=stage | wgpu.ShaderStage.VERTEX, buffer=dict(type="uniform")),
                *[dict(binding=i, visibility=stage, texture=dict(sample_type="unfilterable-float"))
                  for i in (1, 2, 8)]])
        strips = []
        bindings = [[], []]
        for i, entry in enumerate(("fs_ao", "fs_blur_x", "fs_blur_y")):
            layout = filter_layout if i else renderer.layouts[0]
            vertex = entry.replace("fs_", "vs_")
            if grouped:
                vertex = vertex.replace("vs_blur_", "vs_group_")
            strips.append(device.create_render_pipeline(
                layout=device.create_pipeline_layout(bind_group_layouts=[layout]),
                vertex=dict(module=shader, entry_point=vertex, buffers=[
                    dict(array_stride=4, step_mode="instance",
                         attributes=[dict(format="uint32", offset=0, shader_location=0)])]),
                primitive=dict(topology="triangle-strip"),
                fragment=dict(module=fragment, entry_point=entry, targets=[dict(format="rgba16float")])))
            for path in range(2):
                entries = inputs + ([dict(binding=2, resource=outputs[path][i-1].create_view())] if i else [])
                if path and grouped and i:
                    entries.append(dict(binding=8, resource=outputs[path][0].create_view()))
                bound = layout if path else renderer.layouts[int(i > 0)]
                bindings[path].append(device.create_bind_group(layout=bound, entries=entries))

        params = np.array([.48, 1.6, 1, 10000, 0, 0, 1, 1, 0, 0, 1, 1, 0, 1, 1, .45, 2960, 1848, w, h, 0, 0, 0, 0], np.float32)
        z = np.full((h, w), 550, np.float32)
        z[10:140, 10:63] = 520
        full = device.create_buffer_with_data(data=np.array([1], np.uint32), usage=bu.VERTEX)

        def frame(label, whole_view=False, clip=None):
            nonlocal active
            active = 1 - active
            tiles = buffers[active]
            queue.write_buffer(uniform, 0, params)
            queue.write_texture(dict(texture=depth), z, dict(bytes_per_row=w*4), (w, h, 1))
            enc = device.create_command_encoder()
            enc.clear_buffer(tiles)
            compute = enc.begin_compute_pass()
            compute.set_pipeline(compare)
            compute.set_bind_group(0, comparisons[active])
            compute.dispatch_workgroups(columns, rows)
            compute.end()
            for path, pipelines in enumerate((renderer.pipelines[:3], strips)):
                for i, pipeline in enumerate(pipelines):
                    render = enc.begin_render_pass(color_attachments=[dict(view=outputs[path][i].create_view(),
                        load_op="load" if path and not whole_view else "clear",
                        clear_value=(1, 1, 1, 1) if path and grouped and i else (1, 0, 0, 0), store_op="store")])
                    if clip:
                        render.set_scissor_rect(*clip)
                    render.set_pipeline(pipeline)
                    render.set_bind_group(0, bindings[path][i])
                    if path:
                        render.set_vertex_buffer(0, full if whole_view else tiles)
                        render.draw(4, 1 if whole_view else count)
                    else:
                        render.draw(3)
                    render.end()
            queue.submit([enc.finish()])
            for i in range(3):
                def read(path):
                    width, height, _ = sizes[path][i]
                    data = queue.read_texture(dict(texture=outputs[path][i]), dict(bytes_per_row=width*8),
                                              sizes[path][i])
                    return np.frombuffer(data, np.uint16).reshape(height, width, 4)

                reference, actual = read(0), read(1)
                if grouped and i:
                    # Only .r changes during filtering. The normals stay in
                    # the raw target, compared above including the sentinel.
                    reference = reference[:, :, 0]
                    if i == 1:
                        actual = actual.reshape(h, -1)[:, :w]
                    else:
                        actual = actual.transpose(0, 2, 1).reshape(-1, w)[:h]
                self.assertTrue(np.array_equal(reference, actual), (label, i))
            words = np.frombuffer(queue.read_buffer(tiles), np.uint32)
            masks, depths = words[:count], words[count:]
            if label == "halo":
                # The upper-left corner of a tile contributes to all four
                # tiles that touch it. A flat 550-unit receiver is in bin 7.
                for tx in (2, 3):
                    for ty in (2, 3):
                        self.assertEqual(depths[ty*columns + tx], (1 << 7) | (1 << 31))
                self.assertEqual(depths[3*columns + 4], 1 << 7)
            dirty = masks[masks != 0]
            # Dirty strips always mark both axes, even at the last pixel.
            self.assertTrue(np.all((dirty & 0xffff) != 0))
            self.assertTrue(np.all((dirty >> 16) != 0))
            if label == "one pixel":
                # A mark that misses part of a 16x16 tile even in the last
                # blur must survive. A whole tile touches strips 2 and 9
                # or extends farther into both sides of the four-pixel halo.
                axes = np.concatenate((dirty & 0xffff, dirty >> 16))
                self.assertTrue(np.any(((axes & 7) == 0) | (axes < 512)))
            return len(dirty)

        self.assertEqual(frame("first"), count)
        self.assertEqual(frame("unchanged"), 0)
        if w == h == 1:
            z[0, 0] = 0
            self.assertEqual(frame("remove last pixel"), 1)
            frame("single pixel full redraw", whole_view=True)
            return
        # Move and remove a narrow occluder. The derivative stencil, the
        # horizontal filter and the final vertical filter reach different
        # neighboring strips across the seam, including the old location.
        for x, y in ((191, 111), (192, 112), (195, 113), (196, 116), (206, 125), (207, 127)):
            z[y, x] = 506
            self.assertTrue(0 < frame("one pixel") < count)
            z[y, x] = 550
        self.assertTrue(0 < frame("old footprint") < count)
        z[15:33, 63:65] = 535
        self.assertTrue(0 < frame("moving contact across tile boundary") < count)
        z[15:33, 63:65] = 550
        z[-1, -1] = 507
        self.assertTrue(0 < frame("old and new coverage") < count)
        z[-1, -1] = 0
        self.assertTrue(0 < frame("remove receiver") < count)
        params[0] *= 1.4
        self.assertEqual(frame("new projection"), count)
        params[15] = .25
        self.assertEqual(frame("new strength"), count)
        self.assertEqual(frame("unchanged again"), 0)
        # A change to a distant surface cannot affect the foreground's
        # horizon. Local normal and filter support must still be redrawn.
        z.fill(550)
        frame("flat field")
        z[48, 48] = 4100
        frame("halo")
        z[48, 48] = 2080
        self.assertEqual(frame("disjoint depths"), 4)
        z[48, 48] = 550
        frame("restored receiver")
        # Cross depth-bin and tile boundaries in both directions on an
        # incline. Include near-cutoff distances and the saturated bin.
        y, x = np.indices(z.shape)
        for distance in (700, 2170):
            z[:] = distance + (x - 64) * .32 - (y - 80) * .16
            frame("sloped field")
            for value in (distance - 63.9, distance - 64.1, 0, distance + 63.9, distance):
                z[78:82, 62:66] = value
                frame("depth boundary")
        # The same pipeline serves moving cameras and clipped split views.
        # A single full-view sentinel must match the original full triangle.
        frame("full redraw", whole_view=True)
        if not grouped:
            frame("pane", whole_view=True, clip=(13, 23, 217, 179))


if __name__ == "__main__":
    unittest.main()
