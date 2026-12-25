"""Compile-time menu visibility and player-copy contracts, not Android device tests."""
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import unittest
from tools import build
from tests.build_profiles import PROFILES, compiler_flags
from tests.source_tokens import compact_source

ROOT = Path(__file__).resolve().parents[1]


def native_only(source):
    """Drop #ifdef __EMSCRIPTEN__ blocks (and their #else halves stay)."""
    out, skipping, depth = [], False, 0
    for line in source.splitlines():
        stripped = line.strip()
        if not skipping and stripped.startswith('#ifdef __EMSCRIPTEN__'):
            skipping, depth = True, 0
            continue
        if skipping:
            if stripped.startswith('#if'):
                depth += 1
            elif stripped.startswith('#endif'):
                if depth == 0:
                    skipping = False
                    continue
                depth -= 1
            elif stripped.startswith('#else') and depth == 0:
                skipping = False
            continue
        out.append(line)
    return '\n'.join(out)


class PlayerSettings(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (ROOT / 'src/gx/ui/settings.cpp').read_text(encoding='utf-8')
        # Test the actual platform branches with a real C++ preprocessor.
        # Header declarations are irrelevant to row visibility.
        source = re.sub(r'^#include .*$', '', source, flags=re.M)
        cls.variants = {}
        cls.developer = {}
        for platform, defines in [('desktop', ['-DMP6_AURORA_LIVE_AA', '-D_WIN32']),
                                  ('linux', ['-DMP6_AURORA_LIVE_AA', '-U_WIN32']),
                                  ('android', ['-D__ANDROID__', '-DMP6_ENH_MOBILE_PRESETS=1', '-U_WIN32'])]:
            for tools in PROFILES:
                variants = cls.developer if tools else cls.variants
                result = subprocess.run([build.ZIG, 'c++', '-E', '-P', '-x', 'c++',
                                         *compiler_flags(tools), *defines, '-'], input=source,
                                        text=True, capture_output=True, cwd=ROOT, check=True)
                variants[platform] = result.stdout

    def test_desktop_actions_never_appear_on_android(self):
        for text in ['Window Mode', 'Window Size', '.key = "Display"',
                     'Open Save Folder', 'Quick Save (F5)', 'Quick Load (F8)',
                     'Ultra (SSAA']:
            self.assertIn(text, self.variants['desktop'])
            self.assertNotIn(text, self.variants['android'])
        self.assertIn('Drag with one finger', self.variants['android'])
        for text in ['Touch Controls', 'Control Opacity', 'Floating Sticks', 'Edit Layout']:
            self.assertIn(text, self.variants['android'])
            self.assertNotIn(text, self.variants['desktop'])

    def test_shadow_choices_include_mobile_modern_plus(self):
        for platform, source in self.variants.items():
            scales = [1, 4, 8, 16] if platform == 'android' else [1, 4, 16]
            choices = [(int(scale), int(soft)) for scale, soft in
                       re.findall(r'ShadowChoice\s*\{\s*(\d+),\s*(-?\d+)\s*\}', source)]
            self.assertEqual(choices, [(1, -1)] + [(scale, soft) for scale in scales[1:] for soft in (0, 1)])

    def test_options_have_one_logical_home(self):
        expected = {'picture': ['Preset', 'Widescreen', 'Unlocked FPS', 'Edge Smoothing',
                              'Lighting', 'Shadow Quality', 'Ambient Occlusion', 'Texture Sharpness',
                              '2D Art Upscaling', 'Show FPS Counter'],
                    'sound': ['Master Volume', 'More Sound Effects'],
                    'extras': ['Fast Forward', 'Quick Party', 'Free Camera']}
        for platform, source in self.variants.items():
            tabs = dict(re.findall(r'void SettingsWindow::build_(\w+)\((.*?)(?=\nvoid SettingsWindow::|\nbool SettingsWindow::|$)',
                                   source, re.S))
            # Picture delegates to the registered section builders. Collect
            # only sections it calls so a disconnected row fails this test.
            picture = source.split('namespace picture {', 1)[1].split('void SettingsWindow::build_picture', 1)[0]
            sections = dict(re.findall(r'void (\w+)\((.*?)(?=\nvoid |$)', picture, re.S))
            order = re.findall(r'picture::(\w+)\(', tabs['picture'])
            self.assertEqual(order, ['display', 'preset', 'look', 'effects', 'sharpness', 'motion'])
            tabs['picture'] = ''.join(sections[name] for name in order)
            headings = re.findall(r'list\.add_section\("([^"]+)"\)', tabs['picture'])
            if platform == 'android':
                self.assertNotIn('Display', headings)
                self.assertEqual(headings[0], 'Preset')
            else:
                self.assertEqual(headings[:2], ['Display', 'Preset'])
                self.assertEqual(re.findall(r'\.key = "([^"]+)"', sections['display']),
                                 ['Window Mode', 'Window Size', 'Display', 'HDR'])
            for tab, keys in expected.items():
                if tab == 'picture':
                    if platform != 'android':
                        keys = keys + ['VSync']
                    if platform == 'desktop':
                        keys = keys + ['Global Illumination', 'PBR Materials']
                for key in keys:
                    self.assertIn(f'.key = "{key}"', tabs[tab])
                    self.assertEqual(source.count(f'.key = "{key}"'), 1)

    def test_launch_overrides_stay_with_controls_outside_the_present_loop(self):
        ui = ROOT / 'src/gx/ui'
        for name in ('settings_window.cpp', 'settings_inputs.hpp'):
            self.assertNotIn('getenv(', compact_source((ui / name).read_text()))
        for source in self.variants.values():
            for key in ('MP6_ENH_BLOOM', 'MP6_ENH_CAMERA_EFFECTS', 'MP6_ENH_SFX_VOICES'):
                self.assertRegex(source, r'\.isDisabled\s*=\s*\[\]\s*\{[^}]*getenv\("' + key + r'"\)')
        # The native motion suite exercises live preference and runtime changes.

    def test_only_developer_builds_have_diagnostics_and_experimental_controls(self):
        for platform, player in self.variants.items():
            for name in ('Performance Profiler', 'Record Diagnostic', 'Diagnostic Files',
                         'Frame Thread', 'Extra Memory', 'Graphics Driver'):
                with self.subTest(platform=platform, name=name):
                    self.assertNotIn(f'"{name}"', player)
                    if self.developer:
                        self.assertIn(f'"{name}"', self.developer[platform])
            self.assertNotIn('kFpsOverlayCornerNames', player)
            self.assertNotIn('mp6_console_overlay(', player)
            self.assertNotIn('mp6_perf_on', player)
            self.assertIn('cfg().showFps = value ? 1 : 0', player)

    def test_player_setting_inventory(self):
        original = {'Preset', 'Widescreen', 'Shadow Quality', 'Edge Smoothing',
                    'Lighting', 'Ambient Occlusion', 'Bloom', 'Camera Effects', 'Texture Sharpness', '2D Art Upscaling',
                    'Unlocked FPS', 'Show FPS Counter',
                    'Master Volume', 'More Sound Effects', 'Use Microphone', 'Fast Forward',
                    'Quick Party', 'Free Camera', 'Unlock All'}
        for platform, source in self.variants.items():
            platform_keys = ({'Window Mode', 'Window Size', 'Display', 'VSync', 'HDR'} if platform != 'android'
                             else {'Show Touch Controls', 'Control Size', 'Control Opacity',
                                   'Floating Sticks'})
            if platform == 'desktop':
                platform_keys.update(('Global Illumination', 'PBR Materials'))
            self.assertEqual(set(re.findall(r'\.key\s*=\s*"([^"]+)"', source)),
                             original | platform_keys)

    def test_ray_traced_modes_extend_the_existing_windows_selectors(self):
        for platform, source in self.variants.items():
            for row, choices, labels in [
                ('Lighting', 'kLightingModes', ['Original', 'Per-pixel']),
                ('Ambient Occlusion', 'kAmbientOcclusionModes', ['Off', 'Subtle', 'Strong']),
            ]:
                modes = re.search(rf'{choices}\[\]\s*=\s*\{{([^}}]+)\}}', source)
                self.assertIsNotNone(modes)
                self.assertEqual(re.findall(r'"([^"]+)"', modes[1]), labels)
                self.assertRegex(source, rf'\.key = "{row}",\s*\.rasterModes = {choices},')
            gate = 'true' if platform == 'desktop' else 'false'
            self.assertIn(f'constexpr bool kRayTracingMenu = {gate};', source)
            self.assertNotIn('add_section("Ray Tracing")', source)

    def test_no_raw_paths_or_developer_help(self):
        for source in self.variants.values():
            literals = ' '.join(re.findall(r'"(?:[^"\\]|\\.)*"', source))
            for obsolete in ['Free-Run Tick', 'Content Root', 'Clear Path',
                             'frame boundary', 'texel', 'environment lever',
                             'live stacks', 'retail heaps', 'byte-identical']:
                self.assertNotIn(obsolete, literals)

    def test_layout_is_native_not_flattened_art(self):
        ui = ROOT / 'src/gx/ui'
        source = (ui / 'settings_window.cpp').read_text(encoding='utf-8')
        css = (ROOT / 'res/rml/settings.rcss').read_text(encoding='utf-8')
        self.assertEqual(compact_source(source).count('append(mRoot,"storybook-view")'), 1)
        for component in ('story-book', 'book-cover', 'chapter-heading', 'story-preview', 'settings-footer'):
            self.assertNotIn('"' + component + '"', source)
        self.assertNotIn('mp6scene://live', source)
        self.assertIn('mp6scene://live', (ui / 'storybook_view.hpp').read_text())
        self.assertIn('GetDensityIndependentPixelRatio', source)
        self.assertNotIn('.storybook.compact', css)
        self.assertNotIn('card-art', source)
        self.assertNotIn('settings-storybook-approved.png', source)
        self.assertNotIn('color: inherit', css)
        self.assertNotIn('animation-delay', source)

    def test_save_actions_include_the_slot_number(self):
        source = self.variants['desktop']
        self.assertIn('Save to Slot {}', source)
        self.assertIn('Load Slot {}', source)

    def test_live_preview_borrows_the_current_gpu_scene(self):
        # Native code only: the web build's UI texture check reads back on purpose.
        patch = native_only((ROOT / 'third_party/aurora/lib/rmlui/WebGPURenderInterface.cpp').read_text())
        self.assertIn('m_frameSeedView', patch)
        self.assertIn('mp6scene://live', patch)
        self.assertNotIn('CopyTextureToBuffer', patch)
        self.assertNotIn('MapAsync', patch)

    def test_storybook_batches_in_painter_order_without_a_launcher_cap(self):
        view = compact_source((ROOT / 'src/gx/ui/storybook_view.hpp').read_text())
        submit = view.split(compact_source('void submit('), 1)[1].split(
            compact_source('Rml::Texture texture('), 1
        )[0]
        render_draw = view.split(compact_source('void render_draw('), 1)[1].split(
            compact_source('void compile_draw('), 1
        )[0]
        self.assertLess(submit.index('v.position=project'), submit.index('flush_batch()'))
        self.assertIn('texture==mBatchTexture', submit)
        self.assertIn('if(shader){', submit)
        self.assertIn('if(draw.shader)', render_draw)
        self.assertIn('draw.geometry.Render(mOffset,draw.texture,*draw.shader)', render_draw)
        self.assertIn('draw.geometry.Render(mOffset,draw.texture)', render_draw)
        self.assertIn('render_draw(draws.back())', view)
        self.assertIn('offset+index', submit)
        self.assertNotIn('std::sort', submit)
        self.assertLess(view.index(compact_source('flush_batch(); // Submit before restoring')),
                        view.index('SetScissorRegion(oldScissor)'))
        launcher = compact_source((ROOT / 'src/gx/ui/launcher_core.cpp').read_text()).split(
            compact_source('extern "C" int mp6_launcher_run_menu('), 1
        )[1]
        self.assertNotIn('16666667', launcher)
        self.assertNotIn('nextFrameNs', launcher)
        self.assertIn('mp6_host_sleep_ns(1000000ull)', launcher)

    def test_live_scene_alpha_is_not_ui_coverage(self):
        patch = ''.join((ROOT / 'third_party/aurora' / name).read_text() for name in (
            'lib/rmlui/WebGPURenderInterface.cpp', 'lib/rmlui/pipeline.cpp'))
        self.assertIn('SetupRenderState(translation, textureData->m_scene', patch)
        self.assertIn('select(texel.a, 1.0, uniforms.translation.z > 0.5)', patch)

    def test_launcher_turn_and_framed_chapter_icons(self):
        source = compact_source((ROOT / 'src/gx/ui/storybook_view.hpp').read_text())
        launcher = compact_source((ROOT / 'src/gx/ui/prelaunch.cpp').read_text())
        self.assertIn('storybook_geometry::launcher_logo(float(d.x),float(d.y))', source)
        self.assertIn('media_frame(mount.paper);strip(image.x,image.y,image.w,image.h,logo', source)
        self.assertIn('media_corners(mount.paper)', source)
        self.assertNotIn('610*mAxisScale.x/d.x', source)
        self.assertIn('settings->turn_from_launcher(*mStorybook)', launcher)
        motion = compact_source((ROOT / 'src/gx/ui/storybook_motion.hpp').read_text())
        self.assertIn('mMotion.turn_from(source.mMotion)', source)
        self.assertIn('mPrevious=source.state()', motion)
        self.assertIn('storybook_geometry::chapter_tab_offset', motion)
        self.assertIn('state.chapter=="Picture"&&state.inGame', source)
        self.assertNotIn('texture("game-preview")', source)
        self.assertIn('"chapter-picture"', source)
        self.assertIn('media_frame(photo)', source)
        self.assertIn('media_frame(mount.paper)', source)
        self.assertIn('media_corners(photo)', source)
        self.assertIn('media_corners(mount.paper)', source)
        self.assertIn('storybook_geometry::preview_photo(mAxisScale.x,mAxisScale.y,320,274)', source)
        mount = source.split(compact_source('void media_frame('), 1)[1].split(
            compact_source('void page('), 1
        )[0]
        self.assertNotIn('0xb88a33', mount)  # No rigid gold wall-frame rim.
        self.assertNotIn('0xf6cf66', mount)

    def test_native_book_preserves_each_paper_face_and_host_transform(self):
        source = compact_source((ROOT / 'src/gx/ui/storybook_view.hpp').read_text())
        for name in ['book-left', 'book-right', 'paper-left', 'paper-right']:
            self.assertIn('"' + name + '"', source)
            self.assertTrue((ROOT / 'res/menu/storybook' / (name + '.png')).is_file())
        # The left print and the right print must not be substituted/mirrored.
        self.assertIn('art(mSide?"paper-right":"paper-left"', source)
        self.assertNotIn('0,mSide==0,false', source)
        # Entrance, exit, turn and spring timings run against production code in
        # storybook_motion_selftest.cpp, including mid-transition reversals.
        self.assertIn('mLayer==Layer::Brighton?mPose.leftHost:mPose.rightHost', source)
        self.assertIn('p=anchor+(p-anchor)*spring', source)
        self.assertIn('p.y+=70*(1-spring)', source)
        self.assertIn('mAxisScale={size.x/width,size.y/height}', source)
        self.assertIn('storybook_geometry::preview_photo(mAxisScale.x,mAxisScale.y,sceneWidth,sceneHeight)', source)

    def test_scenery_continues_behind_the_book(self):
        source = compact_source((ROOT / 'src/gx/ui/storybook_view.hpp').read_text())
        self.assertNotRegex(source, r'\btext\(caption,')
        self.assertIn(compact_source('float angle=0'), source)
        self.assertIn('x+=std::sin(t*.24f+phase)*2', source)
        self.assertIn('angle=std::sin(t*.24f+phase)*.18f', source)

        def native_points(name, fields):
            body = re.search(r'constfloat' + name + r'\[\]\[' + str(fields) + r'\]=\{(.*?)\};', source, re.S).group(1)
            return [tuple(float(v.strip().rstrip('f')) for v in row.split(','))
                    for row in re.findall(r'\{([^{}]+)\}', body)]

        balloons, stars = native_points('balloons', 5), native_points('sky', 3)
        self.assertEqual(len(balloons), 12)
        self.assertEqual(len(stars), 23)
        for points, xmin, xmax in [(balloons, 100, 770), (stars, 880, 1610)]:
            interior = [p for p in points if xmin < p[0] < xmax and 120 < p[1] < 850]
            self.assertGreaterEqual(len(interior), 8)
            # Both columns and both height bands under the normally opaque book
            # contain decorations; a border-only layout cannot satisfy this.
            for left in [True, False]:
                for top in [True, False]:
                    self.assertTrue(any((p[0] < (xmin+xmax)/2) == left and (p[1] < 485) == top
                                        for p in interior))
        self.assertIn('i<std::size(sky)', source)
        self.assertIn('i<std::size(balloons)', source)
        # Sky first, then the prompt slip and the chapter tabs, both behind the book.
        self.assertLess(source.index('scenery(t);'), source.index('slip();'))
        self.assertLess(source.index('slip();'), source.index('tabs();'))
        self.assertLess(source.index('tabs();'), source.index('binding();'))

    def test_storybook_resources_are_warmed_before_interaction(self):
        ui = (ROOT / 'src/gx/ui/ui.cpp').read_text()
        preload = (ROOT / 'src/gx/ui/settings_preload.cpp').read_text()
        view = compact_source((ROOT / 'src/gx/ui/storybook_view.hpp').read_text())
        init = ui.split('bool initialize() noexcept', 1)[1].split('void shutdown()', 1)[0]
        self.assertLess(init.index('load_font("fonts/TitanOne-Regular.ttf")'),
                        init.index('SettingsWindow::preload_resources()'))
        self.assertLess(init.index('SettingsWindow::preload_resources()'), init.index('sInitialized = true'))
        self.assertIn('void SettingsWindow::preload_resources()', preload)
        for operation in ['StorybookView::preload_resources(*context)',
                          'create_render_texture(1,1,false)', 'geometry.Render({0,0},texture)',
                          'book.prime_paint(context.GetDimensions())', 'warmup.update_storybook()',
                          'encoder.Finish()', 'g_queue.Submit', 'render_worker::synchronize()',
                          'SettingsWindow warmup(true)', 'context->Update()']:
            self.assertIn(compact_source(operation), compact_source(preload))
        for forbidden in ['->Show(', '.show(', 'push_document(', 'cfg_save(', '->enter(',
                          'GetCurrentTexture(', 'g_surface.Present(']:
            self.assertNotIn(forbidden, compact_source(preload))
        self.assertIn('texture.GetDimensions();', view)
        self.assertNotIn('texture("day-mask")', view)
        self.assertIn('CompileShader("luminance-mask"', view)
        self.assertIn('sprite:storybook_art::sprites', view)
        self.assertIn('engine->GenerateString', view)

    def test_full_window_settings_stay_in_display_pixels(self):
        lib = ROOT / 'third_party/aurora/lib'
        ui = (lib / 'rmlui.cpp').read_text()
        self.assertIn('set_frame_lead(fullWindow ? 0. : overlayLead)', ui)
        self.assertIn('needsBackdrop = !fullWindow &&', ui)
        self.assertIn('needsBackdrop ? BaseLayerContent::Scene : BaseLayerContent::Transparent', ui)
        present = (lib / 'aurora.cpp').read_text()
        layer = present.index('if (rmlBindGroup && rmlOverlay')
        self.assertLess(present.index('pass.SetBindGroup(0, presentBindGroup'), layer)
        self.assertIn('rmlFullWindow ? webgpu::g_CopyWindowUiPipeline', present[layer:])
        gpu = (lib / 'webgpu/gpu.cpp').read_text()
        fragment = gpu.split('fn fs_window_ui(', 1)[1].split('}', 1)[0]
        self.assertIn('textureLoad(efb_texture, vec2i(in.pos.xy), 0)', fragment)
        self.assertNotIn('textureSample', fragment)
        self.assertIn('"fs_window_ui", &premultipliedAlphaBlend', gpu)

    def test_storybook_is_full_window_and_inline_only(self):
        patch = ''.join((ROOT / 'third_party/aurora' / name).read_text() for name in (
            'lib/aurora.cpp', 'lib/rmlui.cpp', 'lib/rmlui.hpp', 'include/aurora/rmlui.hpp'))
        self.assertIn('data-full-window-ui', patch)
        self.assertIn('rmlFullWindow', patch)
        self.assertIn('scene_dimensions()', patch)
        settings = (ROOT / 'src/gx/ui/settings_window.cpp').read_text()
        self.assertIn('SetAttribute("data-full-window-ui"', settings)
        self.assertIn('mStorybook->enter(cfg().menuMotion != 0 && (!mPrelaunch || mInGame))', settings)
        self.assertIn('presenting() && (!mPrelaunch || mInGame) && cfg().menuMotion != 0', settings)
        # The hidden-window QA drives pointer, keyboard and controller changes
        # and verifies that Confirm advances without a second picker.
        select = (ROOT / 'src/gx/ui/select_button.cpp').read_text()
        self.assertNotIn('Rml::EventId::Submit', select)
        self.assertNotIn('choice-step', select)
        self.assertNotIn('settings-detail', settings)

    def test_sky_rays_stay_inside_the_translating_mask(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as temporary:
            exe = Path(temporary) / 'storybook_geometry_selftest.exe'
            subprocess.run([build.ZIG, 'c++', '-std=c++17', '-O2', '-UNDEBUG',
                            'tests/native/storybook_geometry_selftest.cpp', '-o', str(exe)],
                           cwd=ROOT, check=True, capture_output=True)
            result = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 0, (result.stdout + result.stderr).decode(errors='replace'))
        source = compact_source((ROOT / 'src/gx/ui/storybook_view.hpp').read_text())
        self.assertIn('storybook_geometry::sky_ray_fixed(a,width,height,mAxisScale.x,mAxisScale.y)', source)
        self.assertNotIn('A day-and-night adventure', source)


if __name__ == '__main__':
    unittest.main()
