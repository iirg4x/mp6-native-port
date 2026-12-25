"""Bloom, HDR, depth of field and motion blur contracts (docs/POST_EFFECTS.md)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import apply_patches, build

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


def read(rel):
    return (ROOT / rel).read_text(encoding='utf-8')


class PostEffects(unittest.TestCase):
    def test_presets_and_config(self):
        enh = read('src/enh/mp6_enhancements.c')
        # Modern gets Subtle bloom; Vanilla and Vanilla Plus stay original.
        self.assertIn('{ 0, 0, 1, MP6_ENH_AA_OFF, 32, 1, 0, 0, 0 },', enh)
        self.assertIn('{ 0, 1, 4, MP6_ENH_AA_FXAA, 32, 4, 0, 0, 0 },', enh)
        self.assertIn('{ 1, 1, 4, MP6_ENH_AA_FXAA, 32, 4, 0, 1, 0 },', enh)
        # The automation store starts at retail: no bloom, no camera effects.
        self.assertIn('static Mp6EnhValues g_enh = { 0, 0, 1, MP6_ENH_AA_OFF, 32, 1, 0, 0, 0 };', enh)
        self.assertIn("'enhancements.sfx_voices': 32,", read('packaging/pwa/content.js'))
        self.assertIn('"MP6_ENH_BLOOM"', enh)
        self.assertIn('"MP6_ENH_CAMERA_EFFECTS"', enh)
        launcher = read('src/gx/ui/launcher_core.cpp')
        for key in ('enhancements.bloom', 'enhancements.camera_effects', 'video.hdr'):
            self.assertEqual(launcher.count(f'"{key}"'), 1, key)  # parsed
            self.assertIn(f'\\"{key}\\"', launcher)  # saved
        self.assertIn('g_cfg.hdr = 0;', launcher)

    def test_preset_selftest_still_derives_tiers(self):
        with tempfile.TemporaryDirectory(prefix='post-fx-', dir=ROOT / 'build') as temporary:
            exe = Path(temporary) / 'enh.exe'
            result = subprocess.run([build.ZIG, 'cc', '-O2', '-Iinclude',
                                     'tests/native/post_effects_preset_selftest.c', 'src/enh/mp6_enhancements.c',
                                     '-o', str(exe)],
                                    cwd=ROOT, capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_phone_preset_table(self):
        with tempfile.TemporaryDirectory(prefix='enh-mobile-', dir=ROOT / 'build') as temporary:
            exe = Path(temporary) / 'enh.exe'
            result = subprocess.run([build.ZIG, 'cc', '-O2', '-Iinclude', '-DMP6_ENH_MOBILE_PRESETS=1',
                                     'tests/native/enh_mobile_preset_selftest.c', 'src/enh/mp6_enhancements.c',
                                     '-o', str(exe)],
                                    cwd=ROOT, capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_settings_rows(self):
        settings = read('src/gx/ui/settings.cpp')
        self.assertIn('.key = "Bloom"', settings)
        self.assertIn('.key = "Camera Effects"', settings)
        # One selector for both camera effects.
        for label in ('"Depth of Field"', '"Motion Blur"', '"Both"'):
            self.assertIn(label, settings)
        hdr = settings.index('.key = "HDR"')
        guard = settings.rindex('#if', 0, hdr)
        self.assertIn('!defined(__EMSCRIPTEN__) && !defined(__ANDROID__)', settings[guard:hdr])
        self.assertIn('aurora_hdr_supported() == 0', settings[hdr:hdr + 1200])

    def test_camera_end_and_replay_hooks(self):
        hsf = read('src/hsf/mp6_ambient_occlusion.c')
        # Ambient occlusion reads the scene depth, then the camera's translucent
        # surfaces get their depth, then the effects read colour and depth.
        end = hsf[hsf.index('        mp6_ao_apply(view);'):]
        self.assertLess(end.index('mp6_dof_surface_depth(camera, 1);'), end.index('mp6_scene_post_apply(view, 1);'))
        self.assertEqual(hsf.count('mp6_dof_surface_depth(camera, 0);'), 2)  # paths without the effects forget them
        self.assertIn('mp6_scene_post_reads_depth(&mp6AoSavedView[camera])', hsf)
        self.assertIn('view->focus = sqrtf(', hsf)
        ao = read('src/gx/ambient_occlusion.cpp')
        self.assertIn('return mp6_enh_ambient_occlusion() || mp6_scene_post_active() || mp6_rt_active();', ao)
        interp = read('src/gx/frame_interp.c')
        self.assertEqual(interp.count('mp6_scene_post_begin_frame();'), 2)
        # Interpolated frames run the effects at their own marker (kind 5),
        # after the replayed surface depth, never at the AO composite's.
        self.assertEqual(interp.count('mp6_scene_post_apply('), 2)  # recorded tick and per-pose replay
        self.assertIn('case 5: mp6_scene_post_apply(&marker->view, 0); break;', interp)
        decode_start = interp.index('static void fi_replay_decode_span(void *context)\n{')
        decode = interp[decode_start:interp.index('\n}', decode_start)]
        self.assertRegex(decode, r'else if \(marker->kind\s*==\s*5\)\s*{\s*'
                                r'mp6_scene_post_apply\(&marker->view, 0\);\s*}')
        self.assertLess(decode.index('fi_submit_segment('), decode.index('mp6_scene_post_apply('))
        self.assertIn('if (s_replayAoCount == 0 && fi_retained()) {', interp)
        self.assertNotIn('s_aoHookPost', interp)
        post = read('src/gx/scene_post.cpp')
        # Only the colour is replaced; alpha, depth, stencil and motion stay.
        self.assertIn('wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue', post)
        self.assertIn('depthState.depthWriteEnabled = false;', post)
        self.assertIn('if (noteMarker) mp6_fi_note_post(view);', post)
        # Only the first camera to draw an area (the world) gets the effects:
        # overlay cameras after a depth clear never blur or refocus the frame.
        self.assertIn('return area.right > area.left && area.bottom > area.top && !overlaps_done(area);', post)
        self.assertIn('if ((!dof && !blur) || !view || !unclaimed_area(*view, area)) return;', post)
        self.assertIn('g_done.clear();', post)
        self.assertIn('governed_depth_of_field() && depth_of_field_scene(noteMarker != 0)', post)
        # Far-only depth of field.
        self.assertIn('smoothstep(focus * 3.0, focus * 12.0, z)', post)
        # A camera aimed by direction (target a unit vector from the eye) has
        # no subject: no depth of field, and no made-up focus distance. It
        # still claims its screen area first, so overlay cameras stay unblurred.
        self.assertIn('return view.focus > view.projection[2] * 2.f;', post)
        claim = post.index('g_done.push_back(area);')
        self.assertIn('if (!has_subject(*view)) dof = 0;\n    if (!dof && !blur) return;', post[claim:claim + 800])
        self.assertIn('p.depth[3] = view->focus;', post)
        # Translucent surfaces: remembered only for a camera whose depth of
        # field will read depth, then drawn depth only where they are the
        # larger part of the pixel. The colour draw is untouched.
        self.assertIn('depth_of_field_scene(true) && has_subject(*view) &&\n', post)
        self.assertIn('unclaimed_area_recording(*view, area) : unclaimed_area(*view, area)', post)
        surface = read('include/mp6_dof_surface_draw.h')
        self.assertIn('!mp6DofSurfaceCamera[Hu3DCameraNo]', surface)
        self.assertIn('if (!mp6_ao_foreground_eligible(draw,face)) return;', surface)
        state = surface[surface.index('static void mp6DofSurfaceState'):surface.index('#else')]
        for call in ('GXSetColorUpdate(GX_FALSE);', 'GXSetAlphaUpdate(GX_FALSE);',
                     'GXSetZMode(GX_TRUE,GX_LEQUAL,GX_TRUE);',
                     'GXSetAlphaCompare(GX_GEQUAL,128,GX_AOP_AND,GX_GEQUAL,128);'):
            self.assertIn(call, state)
        self.assertIn('mp6_fi_capture_surface_begin(modelId,mp6_fi_object_index(modelId,draw->object));', surface)
        self.assertIn('FaceDraw(draw,saved->face,saved->batches);', surface)
        path = 'src/game/hsfdraw.c'
        draw = apply_patches.apply_unified_diff(
            (Path(build.DECOMP) / path).read_text(encoding='utf-8'),
            (ROOT / 'compat/decomp' / (path.replace('/', '__') + '.patch')).read_text(), path)
        self.assertIn('#include "mp6_ao_foliage_draw.h"\n#include "mp6_dof_surface_draw.h"\n', draw)
        self.assertIn('    mp6DofSurfaceRemember(drawObj, face, drawCnt, batches);\n', draw)
        self.assertRegex(draw, r'mp6DofSurfaceState\(\);[^{}]*mp6AoFoliageMaskState\(\);'
                               r'\s*const int foreground = captureForeground && mp6_rt_foreground_hook_begin\(Hu3DCameraNo\);'
                               r'\s*const int water = mp6WaterBegin\(drawObj, omitRaster, face->mat & 0xfff\);'
                               r'\s*if \(!mp6NativeDrawRun\(drawObj, drawCnt, batches, omitRaster\)\) \{'
                               r'\s*GXCallDisplayList\([^{}]*\}\s*if \(water\) mp6_water_end\(\);')
        build_py = read('tools/build.py')
        self.assertEqual(build_py.count('"src/gx/scene_post.cpp"'), 2)

    def test_msaa_skips_empty_streaks_before_snapshot(self):
        upscale = (AURORA / 'lib/gfx/upscale.cpp').read_text(encoding='utf-8')
        post = read('src/gx/scene_post.cpp')
        # This shortcut only holds while both motion sources are single-sample.
        for source in ('is_temporal(g_kind)', 'g_motionWanted.load'):
            start = upscale.index(source, upscale.index('void begin_frame(bool hidden)'))
            self.assertIn('msaaSamples == 1', upscale[start:upscale.index(';', start)])
        apply = post[post.index('void mp6_scene_post_apply('):]
        # The recording thread must still emit the marker. Only the renderer
        # knows the current sample count. Depth of field can use the same area.
        steps = ['if (dof || blur) mp6_fi_note_post(view);', 'mp6_rt_flush();',
                 'g_done.push_back(area);', 'if (!dof && !blur) return;',
                 'const bool msaaBlur = blur && gfx::sample_count() > 1;',
                 'if (msaaBlur && wholeScreen && !showMotion && !writeAll) {',
                 'blur = 0;', 'if (!dof) {',
                 'gfx::resolve_frame_effect({.color = false}, unused) && noteMarker) mp6_fi_note_post(view);',
                 'gfx::resolve_frame_effect({.color = true, .depth = dof != 0,',
                 'job->motionWanted = blur != 0;',
                 'if (job->motionWanted && !msaaBlur && !gfx::push_frame_effect_task(']
        positions = [apply.index(step) for step in steps]
        self.assertEqual(positions, sorted(positions))

    def test_motion_vectors_without_upscaler(self):
        upscale = (AURORA / 'lib/gfx/upscale.cpp').read_text(encoding='utf-8')
        # Motion for the port's effects never jitters and never upscales.
        self.assertIn('g_frameMotion = g_frameTemporal || (g_motionWanted.load', upscale)
        self.assertIn('if (g_frameTemporal) {\n    // Halton(2, 3)', upscale)
        self.assertIn('.temporal = g_frameTemporal,', upscale)
        common = (AURORA / 'lib/gfx/common.cpp').read_text(encoding='utf-8')
        self.assertIn('.motion = frame.motionTexture,', common)

    def test_bloom_runs_after_upscaling(self):
        aurora = (AURORA / 'lib/aurora.cpp').read_text(encoding='utf-8')
        evaluate = aurora.index('gfx::upscale::evaluate(encoder, upscaleParams, viewport)')
        bloom = aurora.index('webgpu::prepare_present_post(encoder);')
        self.assertLess(evaluate, bloom)
        hdr = aurora.index('webgpu::encode_hdr(encoder, surfaceView);')
        self.assertLess(aurora.index('imgui::render(pass, imguiDrawData);'), hdr)
        gpu = (AURORA / 'lib/webgpu/gpu.cpp').read_text(encoding='utf-8')
        # Bloom off: the present shader returns the colour untouched.
        self.assertIn('if (uniforms.bloom_strength <= 0.0) {\n        return vec4<f32>(rgb, 1.0);', gpu)
        self.assertIn('return finish(apply_fxaa(uv, vec2i(in.position.xy - uniforms.frame_origin)), uv);', gpu)
        self.assertIn('surfaceConfiguration.format = HdrSurfaceFormat;', gpu)
        cmake = (AURORA / 'cmake/aurora_core.cmake').read_text(encoding='utf-8')
        self.assertIn('lib/webgpu/post.cpp', cmake)

    def test_bloom_chain_storage_and_four_tap_upsample(self):
        post = (AURORA / 'lib/webgpu/post.cpp').read_text(encoding='utf-8')
        # Levels are 32-bit RGB10A2 holding half the bloom value; the legacy
        # RGBA16Float nine-tap chain stays behind MP6_BLOOM_LEGACY=1.
        self.assertIn('"MP6_BLOOM_LEGACY"', post)
        self.assertIn('return legacy_chain() ? wgpu::TextureFormat::RGBA16Float : wgpu::TextureFormat::RGB10A2Unorm;',
                      post)
        self.assertIn('constexpr float BloomScale = 0.5f;', post)
        self.assertNotIn('BloomFormat', post)
        self.assertEqual(post.count('.format = level_format()'), 2)
        self.assertIn('g_prefilter = make(legacy ? "fs_prefilter" : "fs_prefilter_scaled", nullptr);', post)
        self.assertIn('g_up = make(legacy ? "fs_up" : "fs_up4", &Add);', post)
        # Only the prefilter scales; the down and up filters are linear.
        self.assertIn('* params.scale, 1.0);', post)
        self.assertEqual(post.count('params.scale'), 1)
        # The present shader undoes the scale through the strength it gets.
        self.assertIn('const float unscale = legacy_chain() ? 1.f : 1.f / BloomScale;', post)
        self.assertIn('return 0.12f * unscale;', post)
        self.assertIn('return 0.22f * unscale;', post)
        # The four-tap tent: two bilinear pairs per axis covering texels i-1..i+2.
        up4 = post[post.index('fn fs_up4'):]
        self.assertEqual(up4.count('tap('), 4)
        self.assertIn('let wa = 0.75 - 0.5 * f;', up4)
        self.assertIn('let wb = 0.25 + 0.5 * f;', up4)
        self.assertIn('let pa = (i - 0.5 + w1 / wa) / dims;', up4)
        self.assertIn('let pb = (i + 1.5 + w3 / wb) / dims;', up4)
        # The off stand-in keeps its own format.
        self.assertIn('.label = "Bloom off"', post)
        # The governor passes the level through (Strong is 2), not a 0/1 test.
        scene_post = read('src/gx/scene_post.cpp')
        self.assertIn('< 2 ? mp6_enh_bloom() : 0; }', scene_post)
        self.assertNotIn('return mp6_enh_bloom() &&', scene_post)
        # Timings still add every pass up as "Bloom" unless asked otherwise.
        self.assertIn('gpu_prof::pass_writes(pass_labels() ? label : "Bloom")', post)

    def test_bloom_chain_is_selectable_and_android_uses_four_taps_only_on_adreno_by_default(self):
        post = read('third_party/aurora/lib/webgpu/post.cpp')
        wanted = post[post.index('bool wanted_legacy()'):post.index('bool legacy_chain()')]
        # Adreno defaults to RGB10A2. Other Android adapters retain the float chain.
        self.assertIn('#if defined(__ANDROID__)\n    return g_adapterInfo.vendorID == 0x5143 ? 0 : 1;'
                      '\n#else\n    return 0;\n#endif', wanted)
        self.assertLess(wanted.index('std::getenv("MP6_BLOOM_LEGACY")'), wanted.index('g_adapterInfo.vendorID'))
        self.assertIn("env[0] == '0' || env[0] == '1'", wanted)
        self.assertIn('return (wanted < 0 ? platform : wanted) != 0;', wanted)
        # A change of chain rebuilds pipelines and levels on the worker.
        bloom = post[post.index('const wgpu::TextureView* bloom('):]
        self.assertIn('!g_prefilter || legacy != g_legacy', bloom)
        self.assertIn('g_levelCount = 0;', bloom[:bloom.index('ensure_levels(')])
        self.assertIn('void aurora_set_bloom_chain(int chain);', read('third_party/aurora/include/aurora/aurora.h'))

    def test_effect_governor_moves_only_between_levels_that_change_the_picture(self):
        scene_post = read('src/gx/scene_post.cpp')
        tick = scene_post[scene_post.index('extern "C" void mp6_effect_governor_tick(void)'):]
        tick = tick[:tick.index('extern "C" int mp6_effect_governor_level(void)')]
        # No bare +1/-1 steps: a level that drops nothing is never a step.
        self.assertNotIn('store(level + 1', tick)
        self.assertNotIn('store(level - 1', tick)
        self.assertEqual(tick.count('governor_level_after(level)'), 2)
        self.assertEqual(tick.count('governor_level_before(level)'), 2)
        self.assertIn('case 2: return mp6_enh_bloom() != 0;', scene_post)
        # An empty trial rests four times longer each time, across scenes.
        self.assertIn('rest = rest ? std::min(rest * 4, 900) : 15;', tick)
        self.assertIn('hold = rest;', tick)
        # Steps are written into a capture and perf.py reads them.
        self.assertIn('mp6_perf_line("Y %ld %d %d %d %d"', tick)
        perf = read('tools/perf.py')
        self.assertIn("elif kind == 'Y':", perf)
        self.assertIn('effect governor', perf)


if __name__ == '__main__':
    unittest.main()
