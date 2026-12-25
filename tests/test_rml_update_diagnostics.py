"""Checks for the optional RmlUi Context::Update timing diagnostic patch."""

from pathlib import Path
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from setup.lib import step_aurora  # noqa: E402
from tests.aurora_test_support import pinned_rmlui_source  # noqa: E402
from tools import apply_patches  # noqa: E402
from tools import aurora_deps


PATCH = ROOT / "compat/aurora/deps/rmlui-update-diagnostics.patch"
RELATIVE = "Source/Core/Context.cpp"
CURRENT = ROOT / "build/aurora-release/_deps/rmlui-src" / RELATIVE
BUCKETS = (
    "prelude_ms",
    "hover_ms",
    "data_ms",
    "root_update_ms",
    "layout_ms",
    "release_ms",
)


class RmlUpdateDiagnosticsTests(unittest.TestCase):
    def test_patch_hunks_replay_exactly(self):
        sections = step_aurora.split_patch_sections(PATCH.read_text(encoding="utf-8"))
        self.assertEqual({section["new"] for section in sections}, {RELATIVE})
        for section in sections:
            for hunk in apply_patches._parse_hunks(section["body"]):
                self.assertEqual(hunk["old_count"], len(hunk["old_lines"]))
                self.assertEqual(hunk["new_count"], len(hunk["new_lines"]))

        if not CURRENT.exists():
            self.skipTest(f"generated RmlUi source is unavailable: {CURRENT}")

        baseline = pinned_rmlui_source(RELATIVE)
        replayed = baseline
        for section in sections:
            replayed = apply_patches.apply_unified_diff(replayed, section["body"], label=str(PATCH))
        cache = ROOT / "build/aurora-release/CMakeCache.txt"
        player = cache.is_file() and "AURORA_PLAYER_BUILD:BOOL=ON" in cache.read_text(encoding="utf-8")
        expected = baseline if player else replayed
        self.assertEqual(expected.encode("utf-8", "surrogateescape"), CURRENT.read_bytes())

    def test_player_removes_timing_patch_when_switching_build_types(self):
        patch = PATCH.name
        baseline = pinned_rmlui_source(RELATIVE)
        with tempfile.TemporaryDirectory(prefix="player-rml-") as td:
            root = Path(td)
            target = root / RELATIVE
            target.parent.mkdir(parents=True)
            target.write_bytes(baseline.encode("utf-8", "surrogateescape"))
            original = target.read_bytes()
            for _ in range(2):
                self.assertTrue(step_aurora._apply_patch(apply_patches, str(PATCH), [str(root)]))
                self.assertIn(b'MP6_RML_UPDATE_TIMINGS', target.read_bytes())
                aurora_deps._remove_update_timings(str(root), patch)
                aurora_deps._remove_update_timings(str(root), patch)
                self.assertEqual(target.read_bytes(), original)
            self.assertTrue(step_aurora._apply_patch(apply_patches, str(PATCH), [str(root)]))
            target.write_bytes(target.read_bytes().replace(b'REPORT_PERIOD = 600', b'REPORT_PERIOD = 599'))
            changed = target.read_bytes()
            with self.assertRaises(RuntimeError):
                aurora_deps._remove_update_timings(str(root), patch)
            self.assertEqual(target.read_bytes(), changed)

    def test_diagnostic_contract_is_opt_in_and_bucketed(self):
        source = CURRENT.read_text(encoding="utf-8", errors="surrogateescape")
        self.assertIn('std::getenv("MP6_RML_UPDATE_TIMINGS")', source)
        self.assertIn("static constexpr unsigned REPORT_PERIOD = 600;", source)
        self.assertIn("[MP6-RML-UPDATE-TIMINGS]", source)
        self.assertIn("std::array<Clock::time_point, 7>", source)
        for bucket in BUCKETS:
            self.assertIn(bucket, source)
        self.assertIn("if (enabled)\n\t\t\tmarks[index] = Clock::now();", source)
        self.assertIn("if (!enabled)\n\t\t\treturn;", source)


if __name__ == "__main__":
    unittest.main()
