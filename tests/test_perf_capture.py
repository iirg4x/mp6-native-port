"""Exercise the capture writer with deterministic clocks and real files."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]
MS = 1_000_000


def records(lines, kind):
    return [line.split()[1:] for line in lines if line.startswith(kind + " ")]


def numeric_records(lines, kind):
    return [tuple(map(int, row)) for row in records(lines, kind)]


class PerfCapture(unittest.TestCase):
    @unittest.skipUnless(os.name == "nt", "Windows stack sampler")
    def test_windows_stack_export(self):
        with tempfile.TemporaryDirectory(prefix="perf-stacks-") as temp:
            folder = Path(temp)
            exe = folder / "stacks.exe"
            result = subprocess.run([
                build.ZIG, "cc", "-target", build.TARGET, "-std=c11", "-O2", "-g", "-gcodeview",
                "-I", str(ROOT / "include"), "-I", str(ROOT / "src/host"),
                str(ROOT / "tests/native/cpu_stack_export_selftest.c"),
                "-ldbghelp", "-lpsapi", "-o", str(exe),
            ], capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            env = {k: v for k, v in os.environ.items() if not k.upper().startswith("MP6_SAMPLE")}
            result = subprocess.run([str(exe)], cwd=folder, env=env, capture_output=True,
                                    text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertFalse((folder / "inactive.json").exists())
            self.assertFalse((folder / "empty.json").exists())
            live = json.loads((folder / "live.json").read_bytes())
            wrapped = json.loads((folder / "wrapped.json").read_bytes())

        def decode(doc):
            self.assertEqual(doc["$schema"], "https://www.speedscope.app/file-format-schema.json")
            frames = [frame["name"] for frame in doc["shared"]["frames"]]
            profiles = {}
            for profile in doc["profiles"]:
                self.assertEqual(profile["type"], "sampled")
                self.assertEqual(profile["unit"], "none")
                self.assertEqual(profile["startValue"], 0)
                self.assertEqual(profile["endValue"], len(profile["samples"]))
                self.assertEqual(profile["weights"], [1] * len(profile["samples"]))
                self.assertTrue(all(1 <= len(stack) <= 16 for stack in profile["samples"]))
                profiles[profile["name"]] = [[frames[index] for index in stack]
                                             for stack in profile["samples"]]
            return profiles

        live_profiles = decode(live)
        self.assertEqual(list(live_profiles), ["Game thread"])
        self.assertTrue(any("cpu_stack_parent" in stack[:-1] and stack[-1] == "cpu_stack_leaf"
                            for stack in live_profiles["Game thread"]))
        self.assertEqual(decode(wrapped), {
            "Game thread": [["caller", 'leaf\n"quote"\\backslash\t']],
            "Render worker": [["caller"]],
        })

    def process_totals(self, lines):
        totals = {}
        for addr, *counts in records(lines, "E"):
            entry = int(addr, 16)
            self.assertNotIn(entry, totals)
            totals[entry] = tuple(map(int, counts))
        return totals

    def test_session_lifecycle_and_records(self):
        with tempfile.TemporaryDirectory(prefix="perf-capture-") as temp:
            folder = Path(temp)
            # Replace time() after its standard declaration, including on MinGW.
            clock = folder / "wall_clock.h"
            clock.write_text(
                "#include <time.h>\ntime_t perf_test_time(time_t *);\n#define time perf_test_time\n",
                encoding="ascii",
            )
            exe = folder / "capture.exe"
            result = subprocess.run([
                build.ZIG, "cc", "-std=c11", "-O2", "-include", str(clock),
                "-I", str(ROOT / "include"), "-I", str(ROOT / "src/host"),
                str(ROOT / "src/diag/perf_capture.c"),
                str(ROOT / "tests/native/perf_capture_selftest.c"), "-o", str(exe),
            ], capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            env = {k: v for k, v in os.environ.items()
                   if k.upper() != "MP6_HOST_BASE" and not k.upper().startswith("MP6_PERF")}
            result = subprocess.run([str(exe)], cwd=folder, env=env, capture_output=True,
                                    text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            first = (folder / "first.mp6perf").read_text(encoding="ascii").splitlines()
            paths = list((folder / "captures").glob("play-*.mp6perf"))
            self.assertEqual(len(paths), 2, result.stderr)
            second, third = sorted(path.read_text(encoding="ascii").splitlines() for path in paths)
            result = subprocess.run([str(exe), "restore"], cwd=folder,
                                    env={**env, "MP6_PERF": "restored.mp6perf", "MP6_PERF_TICKS": "4"},
                                    capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            restored = (folder / "restored.mp6perf").read_text(encoding="ascii").splitlines()

        for session, start_tick in ((first, 40), (second, 50), (third, 60)):
            self.assertEqual(session.count("mp6perf 3"), 1)
            self.assertEqual(session[0], "mp6perf 3")
            self.assertEqual(records(session, "I")[0][1:], [
                f"start_tick={start_tick}", "frame_budget_ns=4000000", "tick_budget_ns=16000000",
            ])

        self.assertEqual(numeric_records(first, "F"), [(3 * MS, 100, 1, 40500, 41)])
        self.assertEqual(numeric_records(first, "D"), [(100, 4 * MS), (101, 12 * MS)])
        self.assertEqual(numeric_records(first, "W"), [(100, 4 * MS, 5 * MS)])
        self.assertEqual(records(first, "K"), [
            ["1", "41", str(4 * MS), str(12 * MS), "frame"],
            ["2", "42", str(14 * MS), str(70 * MS), "tick"],
        ])
        self.assertEqual(numeric_records(first, "T"), [
            (41, 14 * MS, 9 * MS, 2 * MS, MS // 2, MS, MS, 123, 456, 0, 7, 0),
            (42, 70 * MS, 0, 0, 0, 0, 0, 0, 0, 54_150_000, 0, 0),
            (43, 71 * MS, 0, 0, 0, 0, 0, 0, 0, 900_000, 0, 0),
            (44, 72 * MS, 0, 0, 0, 0, 0, 0, 0, 6000, 0, 0),
        ])
        self.assertEqual(records(first, "X"), [
            ["42", str(ns), f"{index * 16:x}"]
            for index, ns in ((300, 4_300_000), (299, 3_299_000), (298, 2_298_000))
        ])
        self.assertEqual(records(first, "S"), [["40", "0", "opening"], ["43", str(71 * MS), "menu"]])
        menu = first.index(f"S 43 {71 * MS} menu")
        expected = {index * 16: (1, index * 1000, index * 1000) for index in range(1, 298)}
        expected.update({298 * 16: (2, 2_298_000, 2_298_000),
                         299 * 16: (2, 3_299_000, 3_299_000),
                         300 * 16: (3, 5_200_000, 4_300_000)})
        self.assertEqual(self.process_totals(first[:menu]), expected)
        self.assertCountEqual(records(first[:menu], "A"), [
            [f"{index * 16:x}", f"process_{index}"] for index in range(1, 301)
        ])
        self.assertEqual(self.process_totals(first[menu:]), {300 * 16: (1, 6000, 6000)})
        self.assertEqual(records(first[menu:], "A"), [])

        self.assertEqual(numeric_records(second, "D"), [(200, MS)])
        self.assertEqual(records(second, "A"), [["10", "process_1"]])
        self.assertEqual(self.process_totals(second), {16: (1, MS, MS)})
        self.assertEqual(numeric_records(third, "B"), [(60, 0, 4 * MS, 16 * MS),
                                                       (60, 12 * MS, 8 * MS, 20 * MS)])
        self.assertEqual(numeric_records(third, "D"), [(300, MS), (301, 10 * MS), (302, 20 * MS)])
        self.assertEqual(numeric_records(third, "W"), [(300, 0, MS)])
        self.assertEqual(numeric_records(third, "T"), [
            (61, 32 * MS, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
            (62, 50 * MS, 18 * MS, 0, 0, 0, 0, 0, 0, 0, 2, 0),
        ])
        self.assertEqual(records(third, "K"), [["1", "60", str(MS), str(10 * MS), "frame"]])
        self.assertEqual(self.process_totals(third), {})
        self.assertEqual(numeric_records(restored, "L"), [(42, 5, 32 * MS)])
        self.assertEqual([tick[0] for tick in numeric_records(restored, "T")], [40, 4, 5, 6])
        self.assertEqual(records(restored, "S"), [["40", "0", "menu"], ["5", str(32 * MS), "board"]])
