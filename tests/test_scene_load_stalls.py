"""Game-thread stalls at scene changes (loading workstream).

* Releasing game memory retires resident model geometry
  (mp6_native_models_released). Scene changes free tens of thousands of
  blocks; each used to scan the whole 8192-slot object table (PC board
  session: 30231 scans, 120 ms). The objects are now also kept sorted by
  display-list address, so a release finds its objects by binary search.
  MP6_NATIVE_RELEASE_VERIFY=1 checks the table after every release.
* The scene hold (first frames of a new scene wait for their pipelines) used
  to sleep while the low-priority compile threads built the set; the held
  thread now builds the entries no compile thread has started.
  MP6_PIPELINE_HOLD_HELP=0 restores waiting only.
"""
from pathlib import Path
import unittest

from tests.build_profiles import PROFILES
from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]


def read(path):
    return Path(path).read_text(encoding='utf-8')


class NativeReleaseIndex(unittest.TestCase):
    source = read(ROOT / 'src/hsf/mp6_native_draw.c')

    def test_release_uses_the_address_index(self):
        body = function(self.source, 'mp6_native_models_released')
        self.assertIn('addr_lower(start)', body)
        self.assertIn('addr_lower(end)', body)
        # No whole-table scan outside the verify lever.
        before_verify = body.split('release_verify()')[0]
        self.assertNotIn('for (unsigned slot = 0; slot < NATIVE_TABLE; ++slot)', before_verify)
        self.assertIn('s_byAddrCount -= hi - lo;', body)

    def test_every_table_insert_and_free_keeps_the_index(self):
        body = function(self.source, 'object_for')
        self.assertEqual(body.count('object_build(objPtr, hsf)'), 2)
        self.assertEqual(body.count('addr_add(object);'), 2)
        self.assertEqual(body.count('addr_remove(object);'), 1)
        reset = function(self.source, 'mp6_native_models_reset')
        self.assertIn('s_byAddrCount = 0;', reset)

    def test_index_is_sorted_by_display_list(self):
        lower = function(self.source, 'addr_lower')
        self.assertIn('(uintptr_t)s_byAddr[mid]->dlBuf < (uintptr_t)p', lower)
        self.assertEqual('MP6_NATIVE_RELEASE_VERIFY' in self.source, True in PROFILES)


class ScenePrefetchListSave(unittest.TestCase):
    """The disc prefetch list (mp6_disc_prefetch.txt) is saved at scene
    changes by the prefetch worker, not the game thread (write, rename and,
    on Android, a directory fsync)."""
    source = read(ROOT / 'src/dvd/dvd_files.c')

    def test_scene_change_hands_the_write_to_the_worker(self):
        save = function(self.source, 'scene_list_save')
        self.assertIn('inBackground && g_scenePrefetch == 2', save)
        self.assertIn('item.entry = MP6_PREFETCH_SAVE;', save)
        worker = function(self.source, 'prefetch_worker')
        self.assertIn('if (item.entry == MP6_PREFETCH_SAVE) {', worker)
        self.assertIn('scene_list_write_file(text, ".bg.tmp")', self.source)
        hint = function(self.source, 'mp6_dvd_scene_hint')
        self.assertIn('scene_record_finish_now(1);', hint)

    def test_exit_writes_in_place(self):
        finish = function(self.source, 'scene_record_finish')
        self.assertIn('scene_record_finish_now(0);', finish)
        self.assertIn('mp6_at_exit(scene_record_finish);', self.source)


class SceneHoldHelp(unittest.TestCase):
    source = read(ROOT / 'third_party/aurora/lib/gfx/pipeline_cache.cpp')

    def test_held_thread_builds_queued_first_frame_pipelines(self):
        body = function(self.source, 'wait_for_scene_critical')
        self.assertIn('hold_help_enabled()', body)
        self.assertIn('take_queued_critical_locked(next)', body)
        self.assertIn('finish_pipeline_build(', body)
        # Built outside the lock, and the wait keeps the overall cap.
        self.assertLess(body.index('lock.unlock();'), body.index('timed_build(taken->create)'))
        self.assertIn('scene_hold_cap() - elapsed', body)
        self.assertIn('MP6_PIPELINE_HOLD_HELP', self.source)

    def test_taken_entries_are_kept(self):
        body = function(self.source, 'take_queued_critical_locked')
        self.assertIn('pending.transient = false;', body)
        self.assertIn('g_pipelines.contains(hash)', body)


if __name__ == '__main__':
    unittest.main()
