"""Dawn's blob cache is never emptied under a finished first-launch build.

The cache starts over when it outgrows a fixed budget (256 MB on phones). The
pipeline cache's first-launch build fills it with every recorded pipeline
(4850+, twice that with motion vectors) and then marks itself done. If the
filled cache was over the budget, the next launch emptied it while the mark
stayed, so nothing rebuilt it and every scene compiled its shaders from
scratch in play (40-110 ms a pipeline on phones). Now the budget is at least
twice what the last complete build left, and a launch that does empty
the cache runs the first-launch build again."""
from pathlib import Path
import unittest

from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]
GPU_CACHE = ROOT / 'third_party/aurora/lib/webgpu/gpu_cache.cpp'
PIPELINE_CACHE = ROOT / 'third_party/aurora/lib/gfx/pipeline_cache.cpp'


def read(path):
    return Path(path).read_text(encoding='utf-8')


class DawnCacheBudget(unittest.TestCase):
    def test_budget_never_below_the_last_full_build(self):
        src = read(GPU_CACHE)
        budget = function(src, 'cache_budget_bytes')
        self.assertIn('uintmax_t budget = MaxCacheBytes;', budget)
        self.assertIn('MP6_DAWN_CACHE_BUDGET_MB', budget)
        self.assertIn('cache_meta("full_build_bytes")', budget)
        self.assertIn('budget = std::max(budget, floor * 2);', budget)
        check = function(src, 'cache_check_identity')
        self.assertIn('const uintmax_t budget = cache_budget_bytes();', check)
        self.assertIn('const bool oversized = !ec && size > budget;', check)
        self.assertNotIn('size > MaxCacheBytes', check)

    def test_windows_requires_the_separate_binary_cache(self):
        check = function(read(GPU_CACHE), 'cache_check_identity')
        self.assertIn('#if defined(_WIN32) && defined(AURORA_PLAYER_BUILD)', check)
        self.assertIn('return requireBinaries && (!cache_meta("full_build_bytes")', check)
        self.assertIn('!select_uint64("SELECT EXISTS(SELECT 1 FROM cache)").value_or(0)', check)
        self.assertIn('bool cleared = requireBinaries && !stored;', check)

    def test_clearing_reports_itself_and_forgets_the_build_size(self):
        check = function(read(GPU_CACHE), 'cache_check_identity')
        self.assertTrue(check.startswith('bool cache_check_identity()'))
        clear = check.index('DELETE FROM cache;')
        self.assertLess(clear, check.index("DELETE FROM aurora_meta WHERE key = 'full_build_bytes';"))
        self.assertLess(clear, check.index('cleared = true;'))
        self.assertIn('return cleared;', check)
        note = function(read(GPU_CACHE), 'cache_note_full_build')
        self.assertIn('set_cache_meta("full_build_bytes", std::to_string(bytes));', note)
        self.assertIn('cache_bytes_on_disk()', note)

    def test_a_cleared_cache_runs_the_first_launch_build_again(self):
        src = read(PIPELINE_CACHE)
        self.assertIn('g_dawnCacheCleared = webgpu::cache_check_identity();', function(src, 'initialize_pipeline_cache'))
        needed = function(src, 'aurora_pipeline_warmup_needed')
        self.assertIn('if (stored == g_warmupIdentity && !g_dawnCacheCleared) {', needed)
        poll = function(src, 'aurora_pipeline_warmup_poll')
        # Only a finished build records its size, after its own mark.
        mark = poll.index('write_meta("warmup", g_warmupIdentity);')
        self.assertLess(poll.index('if (built < all || g_warmupThreadsLive'), mark)
        self.assertLess(mark, poll.index('aurora::webgpu::cache_note_full_build();'))
        self.assertLess(mark, poll.index('g_dawnCacheCleared = false;'))


if __name__ == '__main__':
    unittest.main()
