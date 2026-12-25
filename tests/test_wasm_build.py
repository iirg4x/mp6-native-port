"""Web build coverage for large native REL namespaces."""
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from tools import build_wasm


class WasmBuild(unittest.TestCase):
    def test_browser_player_skips_tool_resources(self):
        flags = build_wasm.link_flags("release", False)
        excludes = {flags[i + 1] for i, flag in enumerate(flags) if flag == "--exclude-file"}
        self.assertTrue({"*/res/rml/console.rcss", "*/res/rml/stats.rcss",
                         "*/res/menu/README.md"}.issubset(excludes))
        self.assertIn("-sERROR_ON_UNDEFINED_SYMBOLS=1", flags)

    def test_web_player_strips_link_names_and_local_paths(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(subprocess, "run") as strip:
            script = Path(tmp, "engine.js")
            package = Path(tmp, ".staging", "engine.data")
            script.write_text(
                "// include: C:/sdk/packager.js\n"
                f"const id = '{package.as_posix()}';\n"
                "// end include: /private/sdk/packager.js\n", encoding="utf-8")
            build_wasm.finalize_web_player(tmp, "engine")
            self.assertEqual(script.read_text(encoding="utf-8"), "const id = 'engine.data';\n")
            self.assertEqual(strip.call_args.args[0][1:], [
                "--remove-section=name", "--remove-section=producers", str(Path(tmp, "engine.wasm"))])
            self.assertTrue(strip.call_args.kwargs["check"])

    def test_rel_cpp_searches_web_msl_after_libcxx(self):
        tree = os.path.join(build_wasm.WASM_DIR, "web")
        msl = os.path.join(tree, "msl_override")
        common = build_wasm.common_flags(tree, "release")
        flags = build_wasm.b.rel_cpp_flags(common, msl_override=msl)
        self.assertEqual(common[common.index(msl) - 1], "-I")
        self.assertEqual(flags[flags.index(msl) - 1], "-idirafter")

    def test_long_rel_aliases_reach_both_compiler_passes(self):
        aliases = [f"-DLocalOverlaySymbol{index}=ScopedOverlaySymbol{index}" for index in range(1000)]
        base = ["-DMP6_FEATURE=1", "-include", "dolphin_compat.h"]
        self.assertGreater(len(subprocess.list2cmdline(base + aliases)), 32767)

        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "rel_large.o"
            unit = ("src/REL/large/main.c", aliases, output.name, "common")

            def compile_object(command, **kwargs):
                self.assertEqual(command[-4:], ["-c", unit[0], "-o", str(output)])
                output.write_bytes(b"wasm object")
                return subprocess.CompletedProcess(command, 0, "", "")

            lint_check = patch.object(build_wasm.b, "missing_return_check", return_value=None)
            object_compile = patch.object(build_wasm.subprocess, "run", side_effect=compile_object)
            with lint_check as lint, object_compile as compile_run:
                result = build_wasm.compile_unit(unit, tmp, lambda _flavor, _src: base)
            self.assertTrue(result[2], result[3])
            front_end = compile_run.call_args.args[0][:-7]
            self.assertEqual(lint.call_args.args, (front_end, unit[0]))
            self.assertEqual(front_end[-5:], [
                "-DMP6_FEATURE=1", "-include", str(output) + ".defines.h",
                "-include", "dolphin_compat.h",
            ])
            header = Path(str(output) + ".defines.h")
            self.assertEqual(len(header.read_text(encoding="utf-8").splitlines()), len(aliases))
