"""Regression checks for the native route from instructions to added games.

The instruction overlay selects a row in ``MgDataTbl`` and calls the overlay
manager with that row's ``ovl`` field.  This test follows that data through the
real pinned metadata and overlay table, then checks that the native bridge has
the corresponding recovered row; no overlay falls back to a stub.
"""

from pathlib import Path
import re
import unittest

from tools import apply_patches, native_cpp_overlays, native_overlays
from tests.test_native_minigames import ADDED_C_MODULES


ROOT = Path(__file__).resolve().parents[1]
MGDATA_REL = "include/mgdata.inc"
OVL_TABLE_REL = "include/ovl_table.h"
INST_SETUP_REL = "src/REL/instDll/setup.c"


def _function_body(source, name):
    """Extract a C function definition, tolerating a forward declaration."""
    match = re.search(
        r"(?m)^[ \t]*(?:[A-Za-z_]\w*[ \t]+)+[* \t]*"
        + re.escape(name)
        + r"\s*\([^;{}]*\)\s*\{",
        source,
    )
    if match is None:
        raise AssertionError(f"missing function definition: {name}")
    brace = match.end() - 1
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[match.start() : index + 1]
    raise AssertionError(f"unterminated function: {name}")


def _bridge_rows(source):
    body = source.split("#define MP6_COVERAGE_DLLS(X)", 1)[1]
    body = body.split("#define MP6_ENUM_RECOVERED_DLL", 1)[0]
    rows = {}
    for raw in re.findall(r"^\s+X\(([^)]*)\)", body, re.M):
        fields = [field.strip() for field in raw.split(",")]
        if len(fields) != 7:
            raise AssertionError(f"invalid recovered-DLL row: {raw}")
        rows[fields[0]] = tuple(fields[1:])
    return rows


def _module_number(module):
    match = re.fullmatch(r"m(\d{3})dll", module, re.I)
    if match is None:
        raise AssertionError(f"ADDED_C_MODULES has a non-minigame name: {module}")
    return int(match.group(1))


class AddedMinigameFlow(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        try:
            cls.decomp = Path(apply_patches.require_pinned_decomp())
        except RuntimeError as error:
            raise unittest.SkipTest(str(error))
        cls.modules = tuple(ADDED_C_MODULES) + tuple(
            module for module in native_cpp_overlays.MODULES
            if re.fullmatch(r'm\d{3}dll', module, re.I))
        if not cls.modules:
            raise unittest.SkipTest("no added native minigame modules are registered")

    def test_table_ids_reach_recovered_bridge_rows(self):
        """Each added module's real MgDataTbl row names a recovered DLL path."""
        mgdata = (self.decomp / MGDATA_REL).read_text(encoding="utf-8")
        # Top-level records begin with one tab.  Nested instruction/movie
        # arrays are more deeply indented, so this captures the row's first
        # numeric field together with its name without inventing a table.
        records = {
            int(match.group(2)): int(match.group(1))
            for match in re.finditer(
                r"(?ms)^\t\{\s*\n\s*(\d+),.*?^\s*MG_NAME_M(\d+),",
                mgdata,
            )
        }
        self.assertGreaterEqual(len(records), len(self.modules))

        ovl_table = (self.decomp / OVL_TABLE_REL).read_text(encoding="utf-8")
        overlay_names = [
            match.group(1).casefold()
            for match in re.finditer(r"^DLL\(([^)]+)\)", ovl_table, re.M)
        ]
        bridge = _bridge_rows((ROOT / "src/os/dll_bridge.c").read_text())
        bridge_values = list(bridge.values())

        for module in self.modules:
            number = _module_number(module)
            with self.subTest(module=module):
                self.assertIn(number, records, f"missing MG_NAME_M{number} row")
                overlay_id = records[number]
                expected_overlay = f"m{number:03d}dll"
                self.assertLess(overlay_id, len(overlay_names))
                self.assertEqual(overlay_names[overlay_id], expected_overlay)

                expected_path = f"dll/{expected_overlay}.rel"
                matches = [
                    row for row in bridge_values
                    if row[0].strip('"').casefold() == expected_path
                ]
                self.assertEqual(len(matches), 1, expected_path)
                self.assertEqual(matches[0][3].strip('"').casefold(), expected_overlay)

    def test_instruction_setup_dispatches_to_recovered_rows(self):
        """The instruction screen uses MgDataTbl's overlay, then bridge lookup wins."""
        setup = apply_patches.generated_source(self.decomp, INST_SETUP_REL)
        object_setup = _function_body(setup, "ObjectSetup")
        instruction_process = _function_body(setup, "fn_1_1024")

        self.assertIn("lbl_1_bss_36 = lbl_80265B70.mgNo;", object_setup)
        self.assertIn("lbl_1_bss_20 = &MgDataTbl[lbl_1_bss_36];", object_setup)
        data_load = "fn_800097F4(MgDataTbl[lbl_1_bss_36].dataDir)"
        child_start = "fn_8000DAC0(fn_1_1024"
        self.assertLess(object_setup.index(data_load), object_setup.index(child_start))
        self.assertIn(
            "omOvlCallEx(MgDataTbl[lbl_1_bss_36].ovl, 1, 0, 0);",
            object_setup,
        )
        self.assertIn("omOvlCallEx(lbl_1_bss_20->ovl, 1, 0, 0);", instruction_process)

        bridge_source = (ROOT / "src/os/dll_bridge.c").read_text()
        dispatch = _function_body(bridge_source, "synth_dll_for_path")
        self.assertIn("mp6_recovered_dll_by_path(path)", dispatch)
        self.assertNotIn("stub", dispatch)
        self.assertNotIn("mp6_unavailable_overlay", instruction_process)

    def test_microphone_quiz_parent_reaches_c_children(self):
        """Quiz children consume the parent's MgModeWork and real bridge rows."""
        overlay_names = re.findall(
            r'^DLL\(([^)]+)\)', (self.decomp / OVL_TABLE_REL).read_text(), re.M)
        bridge = _bridge_rows((ROOT / 'src/os/dll_bridge.c').read_text())
        for overlay, module in ((103, 'micquizishidll'), (104, 'micquizmyokodll'), (105, 'micquizohdedll')):
            self.assertEqual(overlay_names[overlay], module)
            self.assertIn(module, native_overlays.support.MODULES)
            self.assertNotIn(module, native_cpp_overlays.MODULES)
            prefix = module.removesuffix('dll')
            self.assertEqual(bridge[prefix][0], '"dll/' + module + '.rel"')
            child = apply_patches.generated_source(self.decomp, 'src/REL/' + module + '/main.c')
            common = apply_patches.generated_source(self.decomp, 'include/REL/micquiz/quiz_common.h')
            self.assertIn('MgModeWork', child + common)
        # Speak Up and its selector both name the overlays.
        for relative in ('src/REL/micquizdll/quiz.c', 'src/REL/micquizseldll/quiz.c'):
            parent = apply_patches.generated_source(self.decomp, relative)
            self.assertIn('MgModeWork', parent)
            self.assertIn('omOvlCallEx(DLL_micquizmyokodll, 1, 0, 0);', parent)
            self.assertIn('omOvlCallEx(DLL_micquizishidll, 1, 0, 0);', parent)
        parent = apply_patches.generated_source(self.decomp, 'src/REL/micquizdll/quiz.c')
        self.assertIn('{ 105, 103, 103, 103, 103, 103 }', parent)
        self.assertIn('omOvlCallEx((OMOVL)lbl_1_data_894[', parent)

    def test_myoko_forced_exit_releases_snapshots_after_wipe_once(self):
        source = apply_patches.generated_source(self.decomp, 'src/REL/micquizmyokodll/main.c')
        update = _function_body(source, 'fn_1_220')
        forced_exit = update[update.index('if (omSysExitReq'):update.index('if (micQuizCountdownState')]
        self.assertNotIn('HuSprAnimKill', forced_exit)
        self.assertIn('process->objFunc = fn_1_148;', forced_exit)
        after_wipe = _function_body(source, 'fn_1_148')
        self.assertEqual(after_wipe.count('HuSprAnimKill('), 1)
        self.assertLess(after_wipe.index('if (WipeCheck() == 0)'), after_wipe.index('HuSprAnimKill('))

    def test_cpp_teardown_precedes_engine_resource_and_heap_cleanup(self):
        if not native_cpp_overlays.FRAMEWORK:
            self.skipTest('no framework overlays enabled')
        source = apply_patches.generated_source(self.decomp, 'src/game/objmain.c')
        cleanup = _function_body(source, 'fn_8003A6E4')
        hook = cleanup.index('mp6_dll_cpp_teardown();')
        for after in ('fn_8008033C();', 'GameMesClose();', 'HuPrcChildKill(', 'HuMemDirectFreeNum('):
            self.assertLess(hook, cleanup.index(after))
        bridge = _function_body((ROOT / 'src/os/dll_bridge.c').read_text(), 'mp6_dll_cpp_teardown')
        for module in native_cpp_overlays.FRAMEWORK:
            self.assertIn('mp6_' + native_cpp_overlays.prefix(module) + '_unload();', bridge)


if __name__ == "__main__":
    unittest.main()
