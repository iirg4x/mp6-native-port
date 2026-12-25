"""A scene's shaders build while the scene before it still plays.

A scene's recorded pipeline set used to be queued only when its overlay
linked, and the game draws the next tick: its first frames then waited on the
black swap frame for the pipelines no ubershader state stands in for (all of
them on phones). PC with phone settings (MP6_GX_UBER_STATES=0, two compile
threads), w01 from the party setup: "260/260 ready after 86 ms", the game
thread parked 87 ms in its submit. The tablet diagnostic of 2026-11-30 built
278 pipelines in the board's first tick and 215 in its second, where 3 draws
waited 7.2 ms.

The game decides its next scene seconds earlier: the party setup commits the
board (fn_1_3CA70) and then plays the departure and a 60-frame wipe; the
instructions screen names its minigame when it starts. Both now announce it
(mp6_scene_next), and Aurora queues that scene's set at the front of the
background queue (aurora_prewarm_pipeline_scene)."""
from pathlib import Path
import unittest

from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]
PIPELINE_CACHE = ROOT / 'third_party/aurora/lib/gfx/pipeline_cache.cpp'


def read(path):
    return Path(path).read_text(encoding='utf-8')


class PrewarmNext(unittest.TestCase):
    def test_party_setup_announces_the_chosen_board(self):
        patch = read(ROOT / 'compat/decomp/src__REL__mdpartydll__mdparty.c.patch')
        self.assertIn('+#include "mp6_events.h" /* [MP6] mp6_scene_next */', patch)
        self.assertIn('+    mp6_scene_next(123 + lbl_80265B70.boardNo);', patch)

    def test_party_setup_board_overlays_are_123_on(self):
        import os
        decomp = os.environ.get('MP6_DECOMP_DIR')
        if not decomp:
            self.skipTest('MP6_DECOMP_DIR not set')
        src = read(Path(decomp) / 'src/REL/mdpartyDll/mdparty.c')
        flow = function(src, 'fn_1_109C')
        self.assertIn('OMOVL boardDll[6] = {\n        123,\n        124,\n        125,\n        126,\n        127,\n        128,',
                      flow)
        self.assertIn('omOvlGotoEx(boardDll[lbl_80265B70.boardNo], TRUE, 0, 0);', flow)
        commit = function(src, 'fn_1_3CA70')
        # The board is committed first; the announcement goes between it and the loader start.
        self.assertLess(commit.index('fn_1_718();'), commit.index('fn_1_64C();'))

    def test_instructions_screen_announces_its_minigame(self):
        src = read(ROOT / 'src/os/mp6_events.c')
        nxt = function(src, 'mp6_event_prefetch_next')
        self.assertIn('mp6_scene_next((long)MgDataTbl[mg].ovl);', nxt)
        self.assertIn('aurora_prewarm_pipeline_scene((uint32_t)ovlNo);', function(src, 'mp6_scene_next'))
        self.assertIn('void aurora_prewarm_pipeline_scene(uint32_t scene)', read(ROOT / 'src/null/shims_manual.c'))
        self.assertIn('void aurora_prewarm_pipeline_scene(uint32_t scene);',
                      read(ROOT / 'third_party/aurora/include/aurora/gfx.h'))

    def test_next_scene_set_is_background_prewarm_queued_without_the_draw_memo(self):
        src = read(PIPELINE_CACHE)
        queue = function(src, 'queue_ahead')
        self.assertNotIn('find_pipeline_impl(', queue)  # its last-lookup memo belongs to the drawing thread
        self.assertIn('std::lock_guard lock{g_pipelineMutex};', queue)
        self.assertIn('if (g_pipelines.contains(hash) || !g_pendingPipelines.insert(hash).second) {', queue)
        self.assertIn('.prewarm = true,', queue)
        self.assertIn('.ahead = true,', queue)
        self.assertIn('prewarm_started_locked();', queue)
        nxt = function(src, 'prewarm_next_pipeline_scene')
        self.assertIn('#ifdef __EMSCRIPTEN__', nxt)
        self.assertIn('if (!g_hasPipelineThread || g_prewarmDisabled || !scene_prewarm_enabled() || !prewarm_next_enabled()) {',
                      nxt)
        self.assertIn('prewarm_row(row, nullptr, nullptr, &ahead);', nxt)
        self.assertIn('g_backgroundPipelineQueue.insert(g_backgroundPipelineQueue.begin(),', nxt)
        # A new announcement drops what the previous one still has queued.
        self.assertLess(nxt.index('if (it->ahead) {'), nxt.index('load_scene_rows(scene)'))
        self.assertIn('MP6_PIPELINE_PREWARM_NEXT', function(src, 'prewarm_next_enabled'))

    def test_shared_ao_preparation_requires_compile_workers_and_the_enabled_effect(self):
        cache = read(PIPELINE_CACHE)
        request = function(cache, 'prewarm_custom_pipeline')
        self.assertIn('!g_hasPipelineThread || g_prewarmDisabled || !scene_prewarm_enabled()', request)
        self.assertIn('PipelinePriority::Background', request)
        self.assertIn('UINT32_MAX, nullptr, Prewarm::Shared', request)
        ao = read(ROOT / 'src/gx/ambient_occlusion.cpp')
        prepare = function(ao, 'mp6_ao_begin_frame_decode')
        self.assertIn('mp6_ao_reduced_depth() && mp6_enh_ambient_occlusion()', prepare)
        self.assertIn('!g_requestedSignalPipelines', prepare)
        self.assertIn('replay_cached_pipeline(&key, sizeof(key))', prepare)
        self.assertIn('gfx::prewarm_custom_pipeline(', prepare)
        self.assertIn('g_requestedSignalPipelines = false;', function(ao, 'mp6_ao_shutdown'))

    def test_scene_in_between_keeps_the_announced_set_building(self):
        scene = function(read(PIPELINE_CACHE), 'set_pipeline_scene')
        self.assertIn('keepAhead = g_nextScene != NoScene && g_nextScene != scene;', scene)
        keep = scene.index('} else if (it->sharedPrewarm || (it->ahead && keepAhead)) {')
        self.assertLess(scene.index('if (it->prewarm && it->warmup && g_hasPipelineThread) {'), keep)
        self.assertLess(keep, scene.index('} else if (it->prewarm) {'))


if __name__ == '__main__':
    unittest.main()
