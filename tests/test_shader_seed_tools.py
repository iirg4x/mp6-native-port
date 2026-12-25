"""tools/generate_shader_seed.py merging and tools/shader_seed_gaps.py, on
small synthetic pipeline caches (Aurora's schema, docs/SHADER_CACHE.md)."""
from contextlib import closing
import sqlite3
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import generate_shader_seed as seed_tool  # noqa: E402
import shader_seed_gaps  # noqa: E402

GX, UBER = seed_tool.TYPE_GX, seed_tool.TYPE_GX_UBER
SCENE = 127


def gx_config(msaa=4, flags=0, tev=0, size=64):
    config = bytearray(size)
    config[0:4] = (7).to_bytes(4, 'little')  # version
    config[4:8] = msaa.to_bytes(4, 'little')
    config[10] = flags
    config[20] = tev
    return bytes(config)


def make_cache(path, configs, rows, version=7):
    """configs: {hash: bytes}; rows: [(scene, type, hash, first_use, main_target)]."""
    con = sqlite3.connect(path)
    con.executescript('''
        CREATE TABLE pipeline_cache (type INTEGER NOT NULL, hash INTEGER NOT NULL, config_version INTEGER NOT NULL,
          config_size INTEGER NOT NULL, config BLOB NOT NULL, first_frame_used INTEGER NOT NULL,
          PRIMARY KEY (type, hash));
        CREATE TABLE pipeline_scene_v2 (scene INTEGER NOT NULL, type INTEGER NOT NULL, hash INTEGER NOT NULL,
          first_use INTEGER NOT NULL, main_target INTEGER NOT NULL, PRIMARY KEY (scene, type, hash));''')
    for h, config in configs.items():
        con.execute('INSERT INTO pipeline_cache VALUES (?, ?, ?, ?, ?, 0)', (GX, h, version, len(config), config))
    con.executemany('INSERT INTO pipeline_scene_v2 VALUES (?, ?, ?, ?, ?)', rows)
    con.commit()
    con.close()


class SeedTools(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.saved = seed_tool.OUT, seed_tool.HARVEST
        seed_tool.OUT = self.dir / 'work'
        seed_tool.HARVEST = seed_tool.OUT / 'harvest'
        (seed_tool.OUT / 'cache' / 'slot0').mkdir(parents=True)
        # The generator's recording: 4x MSAA, no per-pixel lighting or motion.
        make_cache(seed_tool.OUT / 'cache' / 'slot0' / 'pipeline_cache.db', {1: gx_config(tev=1)},
                   [(SCENE, GX, 1, 5, 1), (SCENE, UBER, 99, 0, 1)])

    def tearDown(self):
        seed_tool.OUT, seed_tool.HARVEST = self.saved
        self.tmp.cleanup()

    def merged(self, name='seed.db', old_seeds=()):
        out = self.dir / name
        self.assertEqual(seed_tool.merge(out, old_seeds), 0)
        con = sqlite3.connect(out)
        rows = sorted(con.execute('SELECT scene, type, hash, first_use FROM pipeline_scene_v2'))
        configs = sorted(h for (h,) in con.execute('SELECT hash FROM pipeline_cache'))
        con.close()
        return out, rows, configs

    def test_canonical_config_ignores_player_settings(self):
        plain = gx_config()
        self.assertEqual(seed_tool.canonical_config(GX, gx_config(msaa=1, flags=0x0C), True),
                         seed_tool.canonical_config(GX, plain, True))
        # Offscreen pipelines keep their sample count; line mode is content.
        self.assertNotEqual(seed_tool.canonical_config(GX, gx_config(msaa=1), False),
                            seed_tool.canonical_config(GX, plain, False))
        self.assertNotEqual(seed_tool.canonical_config(GX, gx_config(flags=1), True),
                            seed_tool.canonical_config(GX, plain, True))

    def test_harvest_adds_play_and_folds_settings_variants(self):
        player = self.dir / 'player.db'
        # Real play: the recorded pipeline with motion vectors and per-pixel
        # lighting on (same pipeline), a new one in two settings variants and
        # a tag whose config is gone.
        make_cache(player, {2: gx_config(msaa=1, flags=0x0C, tev=1), 3: gx_config(msaa=1, flags=0x04, tev=2),
                            4: gx_config(msaa=1, tev=2)},
                   [(SCENE, GX, 2, 0, 1), (SCENE, GX, 3, 9, 1), (SCENE, GX, 4, 3, 1), (SCENE, GX, 5, 1, 1)])
        # A runtime cache from an older build: its configs are left out.
        old_build = self.dir / 'old_build.db'
        make_cache(old_build, {6: gx_config(tev=3)}, [(SCENE, GX, 6, 0, 1)], version=6)
        seed_tool.harvest([player, old_build])
        out, rows, configs = self.merged()
        # Pipeline 1 (first used at 0 in play), and 2-4 folded onto 4, the
        # variant without settings bits.
        self.assertEqual(rows, [(SCENE, GX, 1, 0), (SCENE, GX, 4, 3)])
        self.assertEqual(configs, [1, 4])
        self.assertTrue(player.exists())
        gaps = shader_seed_gaps.cache_gaps(player, out)
        self.assertEqual(gaps[SCENE][2], 0)

    def test_update_keeps_the_previous_seed(self):
        # --update: re-recording one scene adds to the seed; other scenes'
        # entries and coverage stay.
        previous = self.dir / 'previous.db'
        make_cache(previous, {7: gx_config(tev=7)}, [(SCENE + 1, GX, 7, 4, 1)])
        con = sqlite3.connect(previous)
        con.execute('CREATE TABLE aurora_meta (key TEXT PRIMARY KEY NOT NULL, value TEXT NOT NULL)')
        con.execute("INSERT INTO aurora_meta VALUES ('coverage', ?)",
                    ('{"character_sets": [], "scenes": {"other": {"charsets": [0, 1, 2], "capsules": [], '
                     '"listed": 0}, "m611dll": {"charsets": [0], "capsules": [], "listed": 0}}}',))
        con.commit()
        con.close()
        (seed_tool.OUT / 'logs').mkdir()
        (seed_tool.OUT / 'logs' / 'm611dll-chars2.log').write_text('Pipeline scene 0x10: 1 recorded\n')
        out = self.dir / 'seed.db'
        self.assertEqual(seed_tool.merge(out, (), previous), 0)
        con = sqlite3.connect(out)
        rows = sorted(con.execute('SELECT scene, type, hash FROM pipeline_scene_v2'))
        coverage = seed_tool.json.loads(con.execute("SELECT value FROM aurora_meta WHERE key = 'coverage'").fetchone()[0])
        con.close()
        self.assertEqual(rows, [(SCENE, GX, 1), (SCENE + 1, GX, 7)])
        self.assertEqual(coverage['scenes']['other']['charsets'], [0, 1, 2])
        self.assertEqual(coverage['scenes']['m611dll']['charsets'], [0, 2])

    def test_only_additive_gx_updates_reuse_the_completed_build(self):
        previous = self.dir / 'previous.db'
        self.assertEqual(seed_tool.merge(previous), 0)
        next_seed = self.dir / 'next.db'
        (seed_tool.OUT / 'cache' / 'extra').mkdir()
        make_cache(seed_tool.OUT / 'cache' / 'extra' / 'pipeline_cache.db',
                   {9: gx_config(tev=9)}, [(SCENE, GX, 9, 1, 1)])
        self.assertEqual(seed_tool.merge(next_seed, keep=previous), 0)
        with closing(sqlite3.connect(previous)) as old, closing(sqlite3.connect(next_seed)) as new:
            base = dict(old.execute('SELECT * FROM aurora_meta'))['seed_id']
            meta = dict(new.execute('SELECT * FROM aurora_meta'))
            self.assertNotEqual(meta['seed_id'], base)
            self.assertEqual(meta['warmup_base'], base)
            for change in ('DELETE FROM pipeline_scene_v2 WHERE hash=1',
                           'UPDATE pipeline_cache SET config_version=99 WHERE hash=1',
                           'UPDATE pipeline_scene_v2 SET main_target=0 WHERE hash=1',
                           'INSERT INTO pipeline_scene_v2 VALUES (127, 2, 11, 1, 1)'):
                with self.subTest(change=change), closing(sqlite3.connect(':memory:')) as changed:
                    new.backup(changed)
                    changed.execute(change)
                    changed.commit()
                    self.assertIsNone(seed_tool.compatible_warmup_base(changed, previous))

    def test_configs_from_old_seeds_keep_rows(self):
        # A pipeline the recording prewarmed from the seed it ran with is only
        # tagged in the recording; its config is in that seed.
        (seed_tool.OUT / 'cache' / 'slot1').mkdir()
        make_cache(seed_tool.OUT / 'cache' / 'slot1' / 'pipeline_cache.db', {}, [(SCENE, GX, 8, 2, 1)])
        old = self.dir / 'old_seed.db'
        make_cache(old, {8: gx_config(tev=8)}, [])
        _, rows, _ = self.merged()
        self.assertNotIn((SCENE, GX, 8, 2), rows)
        _, rows, _ = self.merged('seed2.db', [old])
        self.assertIn((SCENE, GX, 8, 2), rows)

    def test_gaps_counts_missing_per_scene(self):
        player = self.dir / 'player.db'
        make_cache(player, {2: gx_config(msaa=1, flags=0x04, tev=1), 3: gx_config(msaa=1, tev=2)},
                   [(SCENE, GX, 2, 0, 1), (SCENE, GX, 3, 0, 1), (5, GX, 2, 0, 1)])
        seed, _, _ = self.merged()
        gaps = shader_seed_gaps.cache_gaps(player, seed)
        # seed, played, missing from the scene, missing from every scene
        self.assertEqual(gaps[SCENE], (1, 2, 1, 1))
        self.assertEqual(gaps[5], (0, 1, 1, 0))

    def test_capture_stalls_per_scene(self):
        capture = self.dir / 'play.mp6perf'
        capture.write_text('S 1 0 bootdll\nC 2 0 0.00 0.00 3\nS 9 5 w05dll\nC 10 1 225.90 225.90 409\n'
                           'C 11 2 1.00 0.60 4\n')
        stalls = shader_seed_gaps.capture_stalls(capture)
        self.assertEqual(stalls['w05dll'], [3, 226.9, 225.9])
        self.assertEqual(stalls['bootdll'], [0, 0.0, 0.0])


if __name__ == '__main__':
    unittest.main()
