"""EFB attachments nothing reads again are not stored, and the GPU draw-time
report can name what each draw is.

Party mode's star tunnel renders a shadow map into the EFB, copies it with a
clear, then draws the scene. On an Unlocked FPS replay frame the copy is not
made (GX_AURORA_REPLAY_COPY_CLEAR keeps only its clear), so the shadow pass is
read by nothing and is dropped; on every copy-with-clear the depth the next
pass clears is not stored (MP6_EFB_DEAD_STORES=0 turns both off).

A depth that is still one value everywhere at a copy boundary (the shadow map
is drawn without writing depth) is cleared by the next pass instead of being
stored and loaded (MP6_EFB_UNIFORM_DEPTH), and a first draw that fills the
whole target with a constant becomes the pass's clear colour (MP6_CLEAR_FOLD:
the shadow pass's background quad).

MP6_GPU_DRAW_TIMES_EVERY samples more often, and GX2SetDrawTag (written by the
model/layer-hook identity brackets of mp6_fi_model.c) names each draw's owner."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tests.test_frame_resource_lifetimes import declaration, function
from tools import build

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


def read(path):
    return Path(path).read_text(encoding='utf-8')


class EfbDeadStores(unittest.TestCase):
    def setUp(self):
        self.common = read(AURORA / 'lib/gfx/common.cpp')

    def test_lever_defaults_on(self):
        lever = function(self.common, 'efb_dead_stores_enabled')
        self.assertIn('std::getenv("MP6_EFB_DEAD_STORES")', lever)
        self.assertIn("return !(env != nullptr && env[0] == '0');", lever)

    def test_unread_pass_needs_no_reader(self):
        unread = function(self.common, 'efb_pass_unread_after_clear')
        for cond in ('efb_dead_stores_enabled()', 'pass.colorView.Get() == webgpu::g_frameBuffer.view.Get()',
                     '!pass.has_consumer()', '!pass.captureDepthSnapshot', '!pass.outputSnapshot',
                     '!pass.colorSnapshotTarget', '!pass.hasStencil', '!pass.deferColorResolve',
                     '!frame.motionView'):
            self.assertIn(cond, unread)

    def test_replay_boundary_drops_the_unread_pass_before_it_is_queued(self):
        replay = function(self.common, 'replay_copy_clear')
        drop = replay.index('prevPass.discardable = true;')
        self.assertLess(drop, replay.index('enqueue_pass(current_frame_packet()'))
        self.assertIn('if (nextClearsColor && efb_pass_unread_after_clear(current_frame_packet(), prevPass)) {', replay)
        self.assertIn('if (nextClearsDepth || !prevPass.hasDepth) {', replay)
        # Depth kept for the next pass: only the colour store goes.
        self.assertIn('prevPass.colorStoreOp = wgpu::StoreOp::Discard; // (3) above', replay)
        # Single-sampled depth: discarded only when the next pass clears it and nothing snapshots it.
        self.assertIn('} else if (efb_dead_stores_enabled() && nextClearsDepth && !prevPass.captureDepthSnapshot &&\n'
                      '             !prevPass.snapshotDepthDst) {', replay)

    def test_copy_boundary_keeps_depth_for_a_depth_copy(self):
        resolve = function(self.common, 'resolve_pass_into')
        branch = resolve[resolve.index('} else if (efb_dead_stores_enabled() && nextClearsDepth'):]
        branch = branch[:branch.index('enqueue_pass(')]
        self.assertIn('!gx::is_depth_format(resolveFormat)', branch)
        self.assertIn('!prevPass.captureDepthSnapshot', branch)
        self.assertIn('!prevPass.snapshotDepthDst', branch)
        self.assertIn('prevPass.depthStoreOp = wgpu::StoreOp::Discard;', branch)
        # The colour attachment is what a single-sampled copy reads: never discarded here.
        self.assertNotIn('colorStoreOp', branch)

    def test_discardable_pass_is_never_encoded(self):
        render = function(self.common, 'render')
        self.assertLess(render.index('if (passInfo.discardable) {'), render.index('cmd.BeginRenderPass('))


class UniformDepth(unittest.TestCase):
    """MP6_EFB_UNIFORM_DEPTH: a depth that is one value everywhere is cleared, not loaded."""

    def setUp(self):
        self.common = read(AURORA / 'lib/gfx/common.cpp')

    def test_lever_defaults_on_with_a_check_mode(self):
        mode = function(self.common, 'uniform_depth_mode')
        self.assertIn('std::getenv("MP6_EFB_UNIFORM_DEPTH")', mode)
        self.assertIn('if (env == nullptr) return 1;', mode)
        self.assertIn("return env[0] == '0' ? 0 : env[0] == '2' ? 2 : 1;", mode)

    def test_uniform_means_cleared_or_loaded_uniform_and_nothing_written(self):
        end = self.common[self.common.index('bool depth_uniform_at_end(float& value) const {'):]
        end = end[:end.index('\n  }\n')]
        self.assertIn('if (!hasDepth || depthReadOnly || depthWritten || depthLoadOp != wgpu::LoadOp::Undefined) '
                      'return false;', end)
        self.assertIn('value = clearDepthValue;', end)
        self.assertIn('value = depthUniformValue;', end)
        cont = function(self.common, 'uniform_depth_continues')
        # GX clearing anyway, the lever off, or the RT material target (it follows depth clears): nothing to do.
        self.assertIn('if (gxClearsDepth || uniform_depth_mode() == 0 || frame.materialView) return false;', cont)

    def test_every_command_that_may_write_depth_marks_the_pass(self):
        push = function(self.common, 'push_command')
        self.assertIn('bool writesDepth = true;', push)
        gx_draw = push.split('if (data.draw.type == ShaderType::GX) {', 1)[1].split('}', 1)[0]
        clear = push.split('else if (data.draw.type == ShaderType::Clear) {', 1)[1].split('}', 1)[0]
        self.assertIn('writesDepth = data.draw.gx.depthWrite != 0;', gx_draw)
        self.assertIn('testsDepth = data.draw.gx.depthTest != 0;', gx_draw)
        self.assertIn('writesDepth = data.draw.clear.writesDepth;', clear)
        self.assertIn('testsDepth = false;', clear)
        self.assertIn('renderPass.depthTested |= testsDepth;', push)
        self.assertIn('renderPass.depthWritten |= writesDepth;', push)
        # A GX draw writes depth exactly when its pipeline does (gx.cpp).
        gx = read(AURORA / 'lib/gx/gx.cpp')
        self.assertIn('.depthWriteEnabled = config.depthCompare && config.depthUpdate,', gx)
        cp = read(AURORA / 'lib/gx/command_processor.cpp')
        self.assertIn('draw.depthWrite = config.depthCompare && config.depthUpdate ? 1 : 0;',
                      function(cp, 'finish_gx_draw'))
        self.assertIn('draw.depthTest = config.depthCompare ? 1 : 0;', function(cp, 'finish_gx_draw'))
        self.assertIn('uint8_t depthWrite = 1;', read(AURORA / 'lib/gx/pipeline.hpp'))
        # Clears write depth unless they say otherwise; every colour/alpha-only clear says so.
        self.assertIn('bool writesDepth = true;', read(AURORA / 'lib/gfx/clear.hpp'))
        self.assertEqual(self.common.count('.writesDepth = false,'), 3)  # two copy clears, the check draw
        self.assertIn('.writesDepth = false,', read(AURORA / 'lib/dolphin/gx/GXFrameBuffer.cpp'))

    def test_both_copy_boundaries_clear_a_uniform_depth_and_discard_the_store(self):
        for name in ('resolve_pass_into', 'replay_copy_clear'):
            body = function(self.common, name)
            self.assertIn('const bool depthUniform = uniform_depth_continues(current_frame_packet(), prevPass, '
                          'clearDepth, uniformDepth);', body)
            self.assertIn('const bool depthFromUniform = depthUniform && uniform_depth_mode() == 1;', body)
            self.assertIn('const bool nextClearsDepth = clearDepth || depthFromUniform;', body)
            self.assertIn('.clearDepthValue = depthFromUniform ? uniformDepth : clearDepthValue,', body)
            self.assertIn('.clearDepth = nextClearsDepth,', body)
            self.assertIn('newPass.depthUniformClear = depthFromUniform;', body)
            self.assertIn('if (depthUniform && !depthFromUniform) push_uniform_depth_check(msaaSamples, uniformDepth);',
                          body)
            # The store decision is made before prevPass is queued for encoding.
            self.assertLess(body.index('const bool nextClearsDepth'), body.index('enqueue_pass('))

    def test_msaa_skip_still_sees_an_empty_pass(self):
        resolve = function(self.common, 'resolve_pass_into')
        self.assertIn('(!prevPass.clearDepth || prevPass.depthUniformClear) &&', resolve)

    def test_material_target_is_cleared_only_by_a_gx_depth_clear(self):
        self.assertIn('passInfo.clearDepth &&\n                                             !passInfo.depthUniformClear));',
                      self.common)

    def test_check_mode_compares_the_loaded_depth_in_an_occlusion_query(self):
        clear = read(AURORA / 'lib/gfx/clear.cpp')
        self.assertIn('.depthWriteEnabled = config.clearDepth && !config.depthCheck,', clear)
        self.assertIn('.depthCompare = config.depthCheck ? wgpu::CompareFunction::NotEqual : '
                      'wgpu::CompareFunction::Always,', clear)
        check = function(self.common, 'push_uniform_depth_check')
        self.assertIn('g_drawTag = UniformDepthCheckTag;', check)
        self.assertIn('.depthCheck = 1,', check)
        self.assertIn('.depth = value,', check)
        self.assertIn('const bool sampled = cmd.tag == UniformDepthCheckTag &&', self.common)
        self.assertIn('uniform-depth check: frame %llu: %u passes, %u not uniform', self.common)


class ClearFold(unittest.TestCase):
    """MP6_CLEAR_FOLD: a full-screen constant first draw becomes the pass's clear colour."""

    def setUp(self):
        self.cp = read(AURORA / 'lib/gx/command_processor.cpp')
        self.common = read(AURORA / 'lib/gfx/common.cpp')

    def test_lever_defaults_on(self):
        lever = function(self.cp, 'clear_fold_enabled')
        self.assertIn('std::getenv("MP6_CLEAR_FOLD")', lever)
        self.assertIn("return env == nullptr || env[0] != '0';", lever)

    def test_only_a_pending_clear_of_a_fresh_pass(self):
        pending = function(self.common, 'current_pass_clear_pending')
        self.assertIn('return !pass.sealed && pass.clearColor && pass.colorLoadOp == wgpu::LoadOp::Undefined && '
                      '!pass.hasDraws;', pending)
        fold = function(self.cp, 'clear_fold')
        for cond in ('gfx::current_pass_clear_pending()', 'gfx::recording_motion_pass()',
                     'gfx::recording_material_pass()',
                     'if (config.depthCompare && (config.depthFunc != GX_ALWAYS || config.depthUpdate)) return false;',
                     'fold_tev_constant(sc, color)', 'fold_alpha_test_passes(sc.alphaCompare, color[3])',
                     'if (std::memcmp(&jittered, &proj, sizeof(proj)) != 0) return false;',
                     'if (!fold_geometry_covers(g, g.model)) return false;',
                     'gfx::fold_into_pass_clear(color, config.colorUpdate, config.alphaUpdate);'):
            self.assertIn(cond, fold)
        draw = function(self.cp, 'draw_prim')
        self.assertIn('if (!canMerge && !capture && clear_fold(prim, fmt, data + vertexPos, vtxCount, vtxSize)) '
                      'return;', draw)

    def test_retained_reuse_proves_each_fold_again(self):
        self.assertIn('if (g_retainRecording) retained_note_fold(g);', function(self.cp, 'clear_fold'))
        holds = function(self.cp, 'retained_folds_hold')
        self.assertIn('if (!fold_geometry_covers(g, model)) return false;', holds)
        reuse = function(self.cp, 'retained_try_reuse')
        self.assertLess(reuse.index('retained_folds_hold(bytes)'), reuse.index('gfx::retained_reuse()'))
        self.assertIn('fold_into_pass_clear(op.clearColorValue, op.clearColor, op.clearAlpha);',
                      function(self.common, 'retained_reuse'))

    def test_fold_predicates(self):
        gxh = read(AURORA / 'lib/gx/gx.hpp')
        names = ('fold_combine', 'fold_compare', 'fold_alpha_test_passes', 'fold_blend_factor',
                 'fold_geometry_covers')
        geometry = self.cp[self.cp.index('struct FoldGeometry {'):]
        geometry = geometry[:geometry.index('\n};') + 3]
        with tempfile.TemporaryDirectory(prefix='clear-fold-', dir=ROOT / 'build') as tmp:
            folder = Path(tmp)
            (folder / 'alpha_compare.inc').write_text(declaration(gxh, 'AlphaCompare'))
            (folder / 'fold.inc').write_text(geometry + '\n' + '\n'.join(function(self.cp, n) for n in names))
            exe = folder / 'test.exe'
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-I' + str(folder),
                                     '-I' + str(AURORA / 'include'), str(ROOT / 'tests/native/clear_fold_selftest.cpp'),
                                     '-o', str(exe)], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


class DeadDraws(unittest.TestCase):
    def setUp(self):
        self.cp = read(AURORA / 'lib/gx/command_processor.cpp')

    def test_levers_default_on(self):
        body = function(self.cp, 'repeat_drop_enabled')
        self.assertIn('std::getenv("MP6_DRAW_REPEAT_DROP")', body)
        self.assertIn("return env == nullptr || env[0] != '0';", body)
        # Alpha-dead: unset = drop, 0 = off, 2 = draw them tagged for the pixel check.
        mode = function(self.cp, 'alpha_dead_mode')
        self.assertIn('std::getenv("MP6_DRAW_ALPHA_DEAD")', mode)
        self.assertIn('if (env == nullptr) return 1;', mode)
        self.assertIn("return env[0] == '0' ? 0 : env[0] == '2' ? 2 : 1;", mode)

    def test_check_mode_draws_dead_draws_under_their_own_tag_and_counts_pixels(self):
        finish = function(self.cp, 'finish_gx_draw')
        check = finish[finish.index('if (alpha_dead_mode() == 2) {'):finish.index('} else {')]
        self.assertIn('gfx::set_draw_tag(gfx::AlphaDeadCheckTag);', check)
        self.assertNotIn('return;', check)
        self.assertIn('if (active) gfx::set_draw_tag(saved);', finish)
        common = read(AURORA / 'lib/gfx/common.cpp')
        self.assertIn('d.tag != AlphaDeadCheckTag || !d.occluded', common)
        self.assertIn('if (occ[i] != 0) ++visible;', common)

    def test_repeat_needs_identical_bytes_state_and_an_idempotent_pipeline(self):
        repeat = function(self.cp, 'repeats_last_draw')
        self.assertIn('last.vertRange.offset != sRepeatKey.vertOffset', repeat)
        self.assertIn('g_gxState.vtxDesc[i] == GX_INDEX8 || g_gxState.vtxDesc[i] == GX_INDEX16', repeat)
        self.assertIn('std::memcmp(lastVerts, verts, last.vertRange.size) == 0', repeat)
        self.assertIn('pipeline_idempotent(*prepared.config)', repeat)
        idem = function(self.cp, 'pipeline_idempotent')
        self.assertIn('(alpha == 0.f || alpha == 1.f)', idem)
        self.assertIn('config.dstAlpha == UINT32_MAX', idem)
        draw = function(self.cp, 'draw_prim')
        # Only after same_draw_state proved the pipeline, textures and uniforms equal.
        self.assertLess(draw.index('canMerge = same_draw_state(prepared, *lastDraw);'),
                        draw.index('repeats_last_draw(prepared, *lastDraw, prim'))
        # A merged command is no longer one primitive.
        self.assertIn('sRepeatKey = {};', draw)

    def test_alpha_dead_rejects_zero_and_is_proved_per_stage(self):
        kills = function(self.cp, 'alpha_test_kills_all')
        self.assertIn('if (passes || sc.tevStageCount == 0', kills)
        self.assertIn("return false; // texture alpha", kills)
        self.assertIn('cca.matSrc == GX_SRC_REG && g_gxState.colorChannelState[chan + GX_ALPHA0].matColor[3] == 0.f', kills)
        self.assertIn('op.bias == GX_TB_ZERO && isZero(pass.d)', kills)
        self.assertIn('sc.tevSwapTable[stage.tevSwapRas].alpha != GX_CH_ALPHA', kills)
        passes = function(self.cp, 'alpha_compare_passes_zero')
        self.assertIn('case GX_GEQUAL: return ref == 0;', passes)
        finish = function(self.cp, 'finish_gx_draw')
        skip = finish.index('alpha_test_kills_all(prepared.config->shaderConfig)')
        self.assertLess(skip, finish.index('gfx::push_draw_command(draw);'))
        self.assertIn('g_gxState.stateDirty = true;', finish[skip:finish.index('sMergeBarrier = false;')])


class DrawTags(unittest.TestCase):
    def test_tag_reaches_each_command_and_blocks_merging(self):
        common = read(AURORA / 'lib/gfx/common.cpp')
        self.assertIn('uint32_t tag = 0; // [MP6] GX2_SET_DRAW_TAG', common)
        self.assertIn('.tag = g_drawTag,', common)
        self.assertIn('last.tag != g_drawTag', common)
        self.assertIn('MP6_GPU_DRAW_TIMES_EVERY', common)
        self.assertIn('frame.frameId % every() == 0', common)

    def test_stream_length_is_known_to_every_parser(self):
        decoder = read(AURORA / 'lib/gx/command_processor.cpp')
        self.assertIn('CHECK(pos + 4 <= size, "GX2_SET_DRAW_TAG read overrun");', decoder)
        fi = read(ROOT / 'src/gx/frame_interp.c')
        self.assertIn('case GX2_SET_DRAW_TAG:                 len = 4;  break;', fi)

    def test_tags_are_written_only_with_the_lever(self):
        gxa = read(AURORA / 'lib/dolphin/gx/GXAurora.cpp')
        setter = function(gxa, 'GX2SetDrawTag')
        self.assertIn('if (!GX2DrawTagsEnabled() || __gx->inDispList || tag == last) return;', setter)
        self.assertLess(setter.index('__GXSendFlushPrim();'), setter.index('GX_WRITE_AURORA(GX2_SET_DRAW_TAG);'))
        fi = read(ROOT / 'src/hsf/mp6_fi_model.c')
        self.assertIn('if (!draw_tags_owners()) return;', function(fi, 'draw_tag_model'))
        # MP6_GPU_DRAW_TAGS=2: tick tags only, owners left out (draws merge as untagged).
        self.assertIn("s_owners = !(e && e[0] == '2');", function(fi, 'draw_tags_owners'))
        self.assertIn('draw_tag_model(1, s_contextModel);', function(fi, 'mp6_fi_capture_model_begin'))
        self.assertIn('draw_tag_hook(hook_slot, hook_fn);', function(fi, 'mp6_fi_capture_layer_hook_begin'))
        self.assertIn('draw_tag_model(3, s_contextModel);', function(fi, 'mp6_fi_capture_defer_begin'))
        shims = read(ROOT / 'src/null/shims_manual.c')
        self.assertIn('void GX2SetDrawTag(unsigned int tag)', shims)


if __name__ == '__main__':
    unittest.main()
