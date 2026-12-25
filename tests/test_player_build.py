"""Checks for the player binary boundary. No diagnostic workload in the app."""
import io
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from unittest import mock
import zipfile

from setup.lib import common, step_android
from tools import build
from tests.build_profiles import PROFILES, compiler_flags, native_mode

ROOT = Path(__file__).resolve().parents[1]


def player_source(relative, platform):
    # Keep this independent of the platform SDK. Evaluate the actual
    # translation unit's feature guards without pulling in vendor headers.
    src = (ROOT / relative).read_text(encoding='utf-8')
    stripped = re.sub(r'^[ \t]*#[ \t]*include\b.*$', '', src, flags=re.M)
    return subprocess.run(
        [build.ZIG, 'c++', '-E', '-P', '-x', 'c++', platform, '-DAURORA_PLAYER_BUILD=1',
         '-DNDEBUG', *compiler_flags(), '-'],
        input=stripped, encoding='utf-8', capture_output=True, cwd=ROOT, check=True, timeout=30,
    ).stdout


def android_player_source(relative):
    return player_source(relative, '-D__ANDROID__')


class PlayerBuild(unittest.TestCase):
    def test_windows_player_omits_host_diagnostics_and_test_pacing(self):
        desktop = player_source('src/gx/aurora_bridge.c', '-D_WIN32')
        self.assertIn('return !s_dispVsyncOn;', desktop)
        self.assertNotIn('MP6_TEST_NO_TEAR', desktop)
        host = player_source('src/host/host_win32.c', '-D_WIN32')
        self.assertIn('mp6_host_disc_root(', host)
        for marker in ('mp6_host_release_logging_init(', 'logs/mp6.log', 'mp6_host_rss_bytes(',
                       'mp6_host_crash_install(', 'mp6_symbolize_addr(', '[MP6-CRASH]',
                       'MP6_CRASH_VEH', 'MP6_SAMPLE_PROFILE'):
            self.assertNotIn(marker, host)

    def test_heap_reporting_is_limited_to_developer_headless_runs(self):
        for file in ('tools/build.py', 'tools/build_wasm.py'):
            self.assertNotIn('-DMP6_LEAKHUNT_DEBUG', (ROOT / file).read_text())
        self.assertNotIn('[LEAKHUNT] tick=', player_source('src/null/shims_manual.c', '-DMP6_HEADLESS_BUILD'))

    def test_unused_game_reports_leave_no_call_or_format_in_player(self):
        # Use the generated SDK header, as a recovered game unit does. The
        # optimized player must link without an external report function.
        code = r'''
#include <dolphin/os.h>
static int reports;
#if MP6_INPUT_SCRIPTS
void OSReport(const char *msg, ...) { (void)msg; ++reports; }
#endif
int main(void) {
    volatile int progress = 0;
    OSReport("player-report-call: %d", ++progress);
    return progress != 1 || reports != MP6_INPUT_SCRIPTS;
}
'''
        with tempfile.TemporaryDirectory(prefix='player-reports-') as td:
            build.patch_headers(dst_root=td)
            src = Path(td) / 'reports.c'
            src.write_text(code, encoding='utf-8')
            for headless in (False, True):
                with self.subTest(headless=headless):
                    exe = Path(td) / ('headless.exe' if headless else 'player.exe')
                    flags = ['-DMP6_HEADLESS_BUILD=1'] if headless else []
                    subprocess.run([build.ZIG, 'cc', '-I', td, *build.COMMON_FLAGS,
                                    *compiler_flags(), *flags, '-O2', '-g0', str(src), '-o', str(exe)],
                                   cwd=ROOT, check=True, timeout=120)
                    subprocess.run([str(exe)], cwd=ROOT, check=True, timeout=15)
                    if not headless:
                        self.assertNotIn(b'player-report-call:', exe.read_bytes())

    def test_windows_graphics_helper_follows_player_build(self):
        for developer in PROFILES:
            with native_mode(developer), mock.patch.object(build.subprocess, 'run') as run:
                build.stage_raytracing_helper('render')
                self.assertEqual('--player' in run.call_args.args[0], not developer)

        helper = player_source('tools/rt_helper/mp6_rt.cpp', '-D_WIN32')
        self.assertIn('mp6rt_evaluate_view', helper)
        self.assertIn('ExecuteCommandLists', helper)
        self.assertIn('mp6rt_get_status', helper)
        for token in ('mp6rt_get_timing', 'mp6rt_evaluate_timed', 'InteropProfile', 'D3D12_QUERY_TYPE_TIMESTAMP',
                      'ResolveQueryData', 'CreateQueryHeap', 'QueryPerformanceCounter'):
            self.assertNotIn(token, helper)
        bridge = player_source('third_party/aurora/lib/gfx/raytracing.cpp', '-D_WIN32')
        self.assertIn('mp6rt_record_view', bridge)
        self.assertIn('g_submissionRetry.failed', bridge)
        for token in ('mp6rt_get_timing', 'mp6rt_evaluate_timed', 'track_timing', 'gpu_prof', 'MP6_RT_SERIAL_RECORD'):
            self.assertNotIn(token, bridge)
        scene = player_source('src/hsf/mp6_rt_scene.c', '-D_WIN32')
        self.assertIn('mp6_rt_scene_release', scene)
        self.assertNotIn('dump_scene', scene)
        self.assertNotIn('MP6_RT_DUMP_GEOMETRY', scene)

    def test_fps_sampling_and_compiled_out_probes(self):
        with tempfile.TemporaryDirectory(prefix='player-rate-') as td:
            exe = Path(td) / 'fps.exe'
            command = [
                build.ZIG, 'c++', '-std=c++20', '-O0', '-UNDEBUG',
                *compiler_flags(), '-I', str(ROOT / 'include'),
                '-I', str(ROOT / 'src/gx/ui'),
                str(ROOT / 'tests/native/player_frame_rate_selftest.cpp'), '-o', str(exe),
            ]
            subprocess.run(command, cwd=ROOT, check=True, timeout=120)
            subprocess.run([str(exe)], cwd=ROOT, check=True, timeout=15)

    def test_player_overlay_is_opt_in_and_numeric_only(self):
        player = android_player_source('src/gx/ui/overlay.cpp')
        self.assertRegex(player, r'if\s*\(cfg\(\)\.showFps[^)]*\)\s*\{\s*'
                                 r'if \(!mFrameRate.active\(\)\) aurora_set_present_counting\(true\);\s*'
                                 r'if\s*\(const auto reading = mFrameRate.update')
        self.assertRegex(player, r'else if \(mFrameRate.active\(\)\) \{\s*aurora_set_present_counting\(false\);')
        self.assertIn('if (mFrameRate.active()) aurora_set_present_counting(false);', player)
        self.assertEqual(player.count('mFrameRate.update('), 1)
        self.assertIn('fmt::format("{:.0f}", fps)', player)
        for term in ('mp6_display_info_get', 'mp6_console_overlay', 'refresh_stat_overlays',
                     'refresh_shader_chip', 'mp6_perf_on', 'MAILBOX', 'UNCAPPED', ' Hz ', ' FPS"'):
            self.assertNotIn(term, player)

    def test_menu_measurements_are_exclusive_to_the_settings_harness(self):
        for platform in ('-D__ANDROID__', '-D_WIN32'):
            with self.subTest(platform=platform):
                view = player_source('src/gx/ui/storybook_view.hpp', platform)
                music = player_source('src/audio/menu_music.cpp', platform)
                for field in ('mRenderBatches', 'mRenderCalls', 'mGeometryBuilds', 'mGeometryReuses',
                              'mTextGenerations', 'text_cache_count', 'queued_frames', 'track_count',
                              'trackId', 'menu_sounds_played', 'menu_sounds_ready', '++s.played'):
                    self.assertNotIn(field, view + music, field)
                self.assertIn('++mLayoutRevision', view)
                self.assertIn('batch.geometry.Render(', view)
                self.assertIn('SDL_ResumeAudioStreamDevice(stream)', music)
                self.assertIn('SDL_PutAudioStreamData(stream', music)

    def test_disabled_fps_skips_counting_without_blocking_presentation(self):
        source = (ROOT / 'third_party/aurora/lib/aurora.cpp').read_text(encoding='utf-8')
        start = source.index('static std::atomic_bool g_hasPresentedFrame')
        end = source.index('static std::atomic<int64_t> g_presentLatencyNs', start)
        api = source.index('uint64_t aurora_presented_frames(void)')
        api_end = source.index('bool aurora_has_presented_frame(void)', api)
        self.assertEqual(source.count('note_successful_present();'), 2)
        code = """#include <atomic>
#include <cassert>
#include <cstdint>
#define __ANDROID__ 1
#define AURORA_PLAYER_BUILD 1
#define AURORA_ENABLE_GX 1
namespace aurora {
""" + source[start:end] + '}\n' + source[api:api_end] + """
int main() {
    for (int i = 0; i < 600; ++i) aurora::note_successful_present();
    assert(aurora::g_hasPresentedFrame.load() && aurora_presented_frames() == 0);
    aurora_set_present_counting(true);
    for (int i = 0; i < 60; ++i) aurora::note_successful_present();
    assert(aurora_presented_frames() == 60);
    aurora_set_present_counting(false);
    aurora::note_successful_present();
    assert(aurora_presented_frames() == 60);
}
"""
        with tempfile.TemporaryDirectory(prefix='player-present-') as td:
            src = Path(td) / 'present.cpp'
            src.write_text(code, encoding='utf-8')
            exe = Path(td) / 'present.exe'
            subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', str(src), '-o', str(exe)],
                           cwd=ROOT, check=True, timeout=120)
            subprocess.run([str(exe)], cwd=ROOT, check=True, timeout=15)

    def test_release_drops_draw_and_pass_bookkeeping(self):
        renderer = 'third_party/aurora/lib/'
        commands = android_player_source(renderer + 'gfx/common.cpp')
        decoder = android_player_source(renderer + 'gx/command_processor.cpp')
        for term in ('g_drawTag', 'set_draw_tag(', 'passInfo.label', 'pass_label(', 'clearFolds',
                     'push_uniform_depth_check', 'AlphaDeadCheckTag', 'sAlphaDeadDraws', 'g_replayRefusals',
                     'MP6_DRAW_VISIBILITY', 'MP6_CLEAR_FOLD_CONTROL', 'check_read_not_skipped'):
            self.assertNotIn(term, commands + decoder, term)
        self.assertIn('alpha_test_kills_all(prepared.config->shaderConfig)', decoder)
        self.assertIn('gfx::fold_into_pass_clear(color,', decoder)
        self.assertIn('gfx::depth_peek::request_snapshot()', decoder)
        self.assertIn('depth_uniform_at_end(value)', commands)
        # Consume legacy packets even though the profiling value is unused.
        tag = decoder.index('subCmd == GX2_SET_DRAW_TAG')
        self.assertIn('pos += 4;', decoder[tag:decoder.index('subCmd == GX2_BEGIN_WATER', tag)])

    def test_renderer_only_prepares_usable_fallbacks(self):
        cache = 'third_party/aurora/lib/gfx/pipeline_cache.cpp'
        phone = android_player_source(cache)
        desktop = player_source(cache, '-D_WIN32')
        browser = player_source(cache, '-D__EMSCRIPTEN__')
        for source in (phone, desktop, browser):
            for term in ('g_uberOverride', 'MP6_GX_UBER', 'MP6_UBER_VERIFY', 'aurora_gx_set_uber_mode'):
                self.assertNotIn(term, source)
            self.assertIn('static int gx_uber_mode() { return 1; }', source)
            self.assertIn('constexpr bool PrewarmUberSet = !ReleaseOtherScenePipelines;', source)
            self.assertIn('if (!PrewarmUberSet || gx_uber_mode() == 0 || g_prewarmDisabled)', source)
            self.assertIn('load_scene_rows(BootScene)', source)
        for source in (phone, browser):
            self.assertIn('constexpr bool ReleaseOtherScenePipelines = true;', source)
            self.assertIn('perVertex.shaderConfig.perPixelLighting = 0;', source)
        self.assertIn('constexpr bool ReleaseOtherScenePipelines = false;', desktop)
        self.assertNotIn('g_seedStatus', desktop + phone)
        self.assertIn('aurora_pipeline_seed_status()', browser)

    def test_player_queries_only_the_current_refresh_rate(self):
        bridge = android_player_source('src/gx/aurora_bridge.c')
        start = bridge.index('int mp6_display_info_get(')
        query = bridge[start:bridge.index('int mp6_display_vsync_enabled(', start)]
        self.assertIn('SDL_GetDisplayForWindow(win)', query)
        self.assertIn('info.refreshMilliHz = milli;', query)
        self.assertIn('info.refreshHz = (milli + 500) / 1000;', query)
        for term in ('SDL_GetDisplays(', 'SDL_GetDisplayName(', 'snprintf(', 'mp6_host_monotonic_ns('):
            self.assertNotIn(term, query)
        self.assertNotIn('s_dispFollowCount', bridge)
        self.assertIn('s_dispPendingRestore = 1;', bridge)
        ao = android_player_source('src/gx/xegtao/native.hpp')
        self.assertNotIn('scratchCreated', ao)
        self.assertIn('return create_scratch(device, width, height);', ao)

    def test_windowed_player_keeps_saves_without_scripted_exit_work(self):
        bridge = android_player_source('src/gx/aurora_bridge.c')
        main = android_player_source('src/main_native.c')
        ticks = android_player_source('src/null/shims_manual.c')
        state = android_player_source('src/os/savestate.c')
        heap = android_player_source('src/os/malloc_direct.c')
        self.assertIn('mp6_tick_advance();', bridge)
        self.assertIn('mp6_savestate_tick();', ticks)
        self.assertIn('mp6_tick_count++;', ticks)
        self.assertIn('mp6_decode_ahead_tick();', ticks)
        self.assertIn('mp6_savestate_request_save();', bridge)
        self.assertIn('mp6_savestate_request_load();', bridge)
        self.assertIn('aurora_card_flush();', bridge)
        for name in ('mp6_ticks_unlimited', 'mp6_max_ticks', 'MP6_WINDOW_SIZE',
                     'mp6_tick_and_maybe_exit', 'mp6_shims_savestate_capture_host_config',
                     'mp6_malloc_savestate_capture_host_config', 'Mp6SsAllocDiagHostConfig',
                     '[SAVESTATE] F5', '[SAVESTATE] F8', '[MP6-WINDOW]', '[BOOT] %s --'):
            self.assertNotIn(name, bridge + main + ticks + state + heap, name)

    def test_android_player_keeps_mobile_depth_and_budget(self):
        # A developer capture can override either value. The installed game
        # must ignore the same environment, including across later calls.
        env = dict(os.environ, MP6_AO_CAP_PX='384', MP6_AO_FULL_DEPTH='1')
        with tempfile.TemporaryDirectory(prefix='ao-player-', dir=ROOT/'build') as tmp:
            code = Path(tmp)/'viewport.c'
            code.write_text('''
#include "mp6_ao_resolution.h"
#include <stdio.h>
int main(void) {
    unsigned w, h;
    for (int n = 0; n < 2; n++) {
        mp6_ao_working_size(2340, 1080, &w, &h);
        printf("%u %u %d\\n", w, h, mp6_ao_reduced_depth());
    }
    return 0;
}
''')
            for dev in PROFILES:
                with self.subTest(developer=dev):
                    exe = Path(tmp)/('viewport-%d.exe' % dev)
                    subprocess.run([build.ZIG, 'cc', '-Iinclude', '-D__ANDROID__', *compiler_flags(dev),
                                    '-O2', str(code), '-o', str(exe)], cwd=ROOT,
                                   capture_output=True, check=True, timeout=90)
                    run = subprocess.run([str(exe)], env=env, capture_output=True, text=True,
                                         check=True, timeout=10)
                    self.assertEqual(run.stdout.splitlines(), ['384 178 0' if dev else '1200 554 1'] * 2)
        for name in ('src/gx/ambient_occlusion.cpp', 'include/mp6_ao_resolution.h',
                     'include/mp6_ao_foliage_draw.h'):
            with self.subTest(file=name):
                self.assertNotIn('getenv("MP6_AO_', android_player_source(name))

    def test_player_camera_shader_has_no_debug_modes(self):
        post = android_player_source('src/gx/scene_post.cpp')
        self.assertNotIn('[MP6-SCENE-POST]', post)
        for term in ('MP6_SCENE_POST_', 'flags & 4u', 'flags & 8u', 'flags & 12u', 'let preview ='):
            self.assertNotIn(term, post, term)
        for term in ('if (unchanged) { discard; }', 'fn motion_blur(', 'fn depth_of_field(',
                     'let count = 20;', 'let count = 8;'):
            self.assertIn(term, post)

    def test_player_repairs_models_and_restores_audio_without_reports(self):
        loader = android_player_source('src/hsf/hsf_load_native.c')
        check = android_player_source('src/hsf/hsf_validate_internal.h')
        audio = android_player_source('src/audio/msm_savestate.c')
        state = android_player_source('src/os/savestate.c')
        mods = android_player_source('src/mods/unlock_all.c')
        for marker in ('sanitizedFaceCorners', 'c->oobFaceCorners++', 'voicesDropped',
                       'audio re-synced:', 'console reset requested', 'rebooted from the power-on image',
                       'reset to the system menu', '[MODS] Unlock All:'):
            self.assertNotIn(marker, loader + check + audio + state + mods, marker)
        self.assertIn('SanitizeMeshFaceCorners(', loader)
        self.assertIn('mp6_msm_savestate_restore_voice(', audio)
        self.assertIn('g_setting = enabled;', mods)

    def test_player_model_loader_always_uses_real_models(self):
        loader = android_player_source('src/hsf/hsf_load_native.c')
        self.assertNotIn('MP6_HSF_STUB', loader)
        self.assertNotIn('mp6_load_hsf_stub', loader)
        self.assertIn('return mp6_load_hsf_native(dataPtr, stringTableOut);', loader)
        self.assertIn('mp6_hsf_preflight(', loader)

    def test_player_does_not_link_tool_objects(self):
        with mock.patch.object(build, 'verify_host_section_sources'), \
             mock.patch.object(build, 'game_sources', return_value=[]), \
             mock.patch.object(build, 'board_sources', return_value=[]), \
             mock.patch.object(build, 'native_rel_sources', return_value=[]):
            def sources(developer):
                with native_mode(developer):
                    return {Path(p).name for p, *_ in build.collect_units(headless=False, android=True)}
            player = sources(False)
            developer = sources(True) if True in PROFILES else None
        self.assertTrue({'frame_interp.c', 'mp6_events.c', 'overlay.cpp', 'msm_bridge.c'} <= player)
        tools = {'perf_capture.c', 'load_trace.c', 'gameplay_trace.c', 'frame_dump.c', 'shadow_dump.c',
                 'console.cpp', 'console_stats.c', 'console_core.c', 'mp6_draw_census.c', 'msm_diag.c',
                 'mp6_hsf_dl_dump.c', 'wav_writer.c', 'test_capsule_sweep.c', 'log.c',
                 'hwcast.c', 'input_script.c', 'board_runtime.c'}
        self.assertFalse(tools & player)
        if developer is not None:
            self.assertTrue(tools <= developer)

    def test_release_keeps_android_entry_points_without_logging(self):
        app = b'Lcom/mp6/game/Mp6Activity;\0Lcom/mp6/game/Mp6Speech;\0nativeResult\0mp6TreeImportStart'
        sdl = b'Lorg/libsdl/app/SDLActivity;\0onNativeKeyDown'

        def check(first, second):
            with zipfile.ZipFile(io.BytesIO(), 'w') as apk:
                apk.writestr('classes.dex', first)
                apk.writestr('classes2.dex', second)
                step_android._verify_player_payload(apk, apk.namelist(), release=True)

        check(app, sdl)
        for marker in (b'Landroid/util/Log;', b'printStackTrace', b'Mp6ContentImport'):
            with self.subTest(marker=marker), self.assertRaises(common.SetupError):
                check(app, sdl + b'\0' + marker)
        with self.assertRaisesRegex(common.SetupError, 'missing Android entry points'):
            check(app.replace(b'nativeResult', b''), sdl)

    def test_apk_rejects_mixed_builds(self):
        def inspect(name, data):
            with zipfile.ZipFile(io.BytesIO(), 'w') as apk:
                apk.writestr(name, data)
                step_android._verify_player_payload(apk, apk.namelist())
        inspect('lib/arm64-v8a/libmp6game.so', b'Show FPS Counter\0video.show_fps\0')
        for item in [('classes2.dex', b'com/mp6/game/Mp6DiagnosticProvider'),
                     ('AndroidManifest.xml', 'android.permission.INTERNET'.encode('utf-16le')),
                     ('lib/arm64-v8a/libmp6game.so', b'example\0mp6_perf_frame\0'),
                     ('lib/arm64-v8a/libmp6game.so', b'[CONTENT] import complete'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_HSF_STUB'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_CLEAR_FOLD_CONTROL'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_DRAW_VISIBILITY'),
                     ('lib/arm64-v8a/libmp6game.so', b'[MP6-SKIP-READ]'),
                     ('lib/arm64-v8a/libmp6game.so', b'[MIC] no recording device'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_RML_UPDATE_TIMINGS'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_AO_AB_GPU'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_AO_XEGTAO_DENOISE'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_AO_TILES'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_AO_FULL_DEPTH'),
                     ('lib/arm64-v8a/libmp6game.so', b'mp6_diag_om_tallies'),
                     ('lib/arm64-v8a/libmp6game.so', b'mp6_input_script_advance'),
                     ('lib/arm64-v8a/libmp6game.so', b'[MP6-SLOW-CALL]'),
                     ('lib/arm64-v8a/libmp6game.so', b'[MP6-FT] deferred ticks='),
                     ('lib/arm64-v8a/libmain.so', b'mp6shell: windowed boot'),
                     ('lib/arm64-v8a/libmp6game.so', b'mp6_hwcast_saturation_report'),
                     ('lib/arm64-v8a/libmp6game.so', b'aurora::system_info'),
                     ('lib/arm64-v8a/libmp6game.so', b'mp6_coro_slots_peak'),
                     ('lib/arm64-v8a/libmp6game.so', b'mp6_host_rss_bytes'),
                     ('lib/arm64-v8a/libmp6game.so', b'aurora_replay_refusals'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_GX_UBER_STATES'),
                     ('lib/arm64-v8a/libmp6game.so', b'aurora_gx_set_uber_mode'),
                     ('lib/arm64-v8a/libmp6game.so', b'Error: Not Found %s for ObjPosGet'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_SCENE_POST_SHOW_MOTION'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_SCENE_POST_WRITE_ALL'),
                     ('lib/arm64-v8a/libmp6game.so', b'MP6_SCENE_POST_MB_TAPS'),
                     ('lib/arm64-v8a/libmp6game.so', b'[MP6-GPU-DRAWS]'),
                     ('lib/arm64-v8a/libmp6game.so', b'mp6_display_follow_count'),
                     ('lib/arm64-v8a/libmp6game.so', b'[MP6-AO] XeGTAO scratch'),
                     ('lib/arm64-v8a/libmp6game.so', b'[MP6-DISPLAY] swapchain follow:'),
                     ('assets/res/rml/console.rcss', b''), ('assets/res/rml/stats.rcss', b''),
                     ('assets/dev/config', b'')]:
            with self.subTest(entry=item[0]), self.assertRaises(common.SetupError):
                inspect(*item)


if __name__ == '__main__':
    unittest.main()
