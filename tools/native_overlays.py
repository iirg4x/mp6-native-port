"""Recovered REL overlays compiled into the native build, and their namespaces.

Each overlay was linked as its own REL, so its address-derived fn_1_*/lbl_1_*
names are local to it. The native build links every overlay together and gives
each one a -D namespace. Add an overlay only with its ABI adaptation, reset
owners, loader entry and tests; never enable overlays by globbing the checkout.
Importing this module must not touch the decomp checkout.
"""
from pathlib import Path
import re

try:
    from . import native_cpp_overlays
except ImportError:
    import native_cpp_overlays

LOCAL_SYMBOL_RE = re.compile(r"\b(?:fn_1_|lbl_1_)[A-Za-z0-9_]+")
LIFECYCLE = ("_prolog", "_epilog", "_ctors", "_dtors")
# The recovered files include PPC libc's fdlibm.h, whose matherr ABI is not the
# host's; every consumer only needs standard math, so take it from native libc.
BASE_FLAGS = ["-D_FDLIBM_H", "-include", "math.h"]


def symbols_from_files(paths):
    """Every REL-local symbol in *paths* (a set: shared headers define once)."""
    names = set()
    for path in paths:
        names.update(LOCAL_SYMBOL_RE.findall(Path(path).read_text(encoding="utf-8")))
    return names


def namespace_flags(paths, prefix, extra_names=()):
    """Sorted -D aliases for the local symbols of *paths* plus *extra_names*."""
    names = set(extra_names) | symbols_from_files(paths)
    return ["-D" + name + "=" + prefix + "_" + name.lstrip("_") for name in sorted(names)]


class Overlays:
    """A group of overlays: {module: units}, compiled with shared flags."""

    def __init__(self, modules, flags=(), extra_flags=None, object_setup=True, minigame=False):
        self.MODULES = modules
        self.flags = list(flags)
        self.extra_flags = extra_flags or {}  # module or (module, unit) -> flags
        self.extra_names = LIFECYCLE + (("ObjectSetup",) if object_setup else ())
        self.minigame = minigame

    @property
    def UNITS(self):
        (units,) = self.MODULES.values()
        return units

    @staticmethod
    def source_path(module, unit):
        """A unit is a stem in its module, or a shared decomp-relative source
        compiled in this overlay's namespace."""
        return unit if unit.startswith("src/REL/") else f"src/REL/{module}/{unit}.c"

    def namespace_flags(self, decomp, module=None):
        module = module or next(iter(self.MODULES))
        root = Path(decomp)
        files = [root / self.source_path(module, unit) for unit in self.MODULES[module]]
        if self.minigame:  # minigame headers are named by the module number
            prefix = module[:4]
            for entry in (root / "include/REL").iterdir():
                if entry.name.lower().startswith(prefix.lower()):
                    files.extend(entry.rglob("*.h") if entry.is_dir() else [entry])
        else:
            prefix = module.lower().removesuffix("dll")
            files.extend(sorted((root / "include/REL" / module).glob("*.h")))
        extra_names = set(self.extra_names)
        if module in ("micquizdll", "micquizseldll", "micquizmyokodll", "micquizishidll", "micquizohdedll"):
            # This implementation header is compiled once into each quiz REL.
            # Its descriptive symbols need the same per-overlay isolation as
            # the address-derived names, including declarations in sibling TUs.
            files.append(root / "include/REL/micquiz/quiz_common.h")
            header = root / "include/REL" / (module + ".h")
            if header.is_file():
                files.append(header)
            for path in files:
                extra_names.update(re.findall(r"\b(?:MicQuiz|micQuiz|gap_)\w+", path.read_text(encoding="utf-8")))
        return namespace_flags(files, prefix, extra_names)

    def sources(self, decomp):
        for module, units in self.MODULES.items():
            flags = self.namespace_flags(decomp, module) + BASE_FLAGS + self.flags
            flags += self.extra_flags.get(module, [])
            for unit in units:
                yield self.source_path(module, unit), flags + self.extra_flags.get((module, unit), [])


HSFEX = ["-include", "game/hsfex.h"]
FABS = ["-D__fabs=__builtin_fabs"]

# runtime.c is the PPC compiler runtime, supplied by the native toolchain.
minigames = Overlays({
    'm699Dll': ('collision', 'm699effect', 'main', 'model', 'player', 'player_setup', 'score', 'system'),
    'm679dll': ('prolog', 'maze', 'timer'),
    'm678Dll': ('sequence_hooks',),
    'm669DLL': ('startup', 'collision', 'game'),
    'm663dll': ('com_player', 'game', 'game_init', 'main', 'score', 'sound_control', 'sound_stop', 'text_bss', 'transition', 'transition_constants'),
    'm661dll': ('main', 'object_motion', 'object_setup', 'player_paths', 'round_result', 'score', 'sound', 'score_display'),
    'm645DLL': ('collision', 'object', 'process', 'route_node', 'route_selection', 'setup', 'vector_bounds', 'src/REL/m645DLL/shared/prolog.c'),
    'm641Dll': ('collision', 'ease', 'main', 'player', 'score', 'stage', 'vector'),
    'm615DLL': ('main', 'startup', 'geometry', 'collision', 'game'),
    'm614Dll': ('main',),
    'm607DLL': ('minigame', 'src/REL/m607DLL/shared/prolog.c'),
    'm606Dll': ('camera',),
    'm601Dll': ('sequence_callbacks', 'shared'),
    'm602Dll': ('prolog', 'sequence', 'support', 'stage', 'effect', 'player', 'ui'),
    'm608dll': ('prolog', 'sequence', 'setup', 'helpers', 'score', 'sprite', 'ai', 'data'),
    'm609dll': ('startup', 'course', 'intro', 'model_setup', 'player', 'texture_matrix'),
    'm612dll': ('prolog', 'm612', 'tables'),
    'm613Dll': ('sequence', 'camera', 'player', 'geometry', 'bitmap', 'progress', 'easing'),
    'm617dll': ('prolog', 'sequence', 'player', 'scene', 'result', 'player_com', 'sprite'),
    'm618dll': ('prolog', 'sequence', 'game'),
    'm619Dll': ('scene', 'motion_callbacks', 'particle_setup', 'player'),
    'm620Dll': ('text_00000', 'text_0117C', 'text_49F8', 'text_64A8', 'text_0B7D4', 'text_0ED3C', 'text_F180'),
    'm621dll': ('prolog', 'm621', 'gameplay'),
    'm625Dll': ('camera', 'stage', 'player', 'falling_objects', 'main', 'sequence', 'score_box'),
    'm626Dll': ('text_00000', 'text_0052C', 'text_04284', 'collision', 'effects', 'player', 'scenery', 'support'),
    'm627dll': ('startup', 'gameplay'),
    'm629Dll': ('m629',),
    'm630dll': ('prolog', 'sequence', 'game', 'player'),
    'm631Dll': ('actor', 'game', 'utilities'),
    'm632dll': ('prolog', 'sequence', 'game', 'grid', 'qsort'),
    'm633dll': ('prolog', 'early', 'input_model', 'audio_helper', 'setup',
                'model_id', 'middle', 'angle', 'camera'),
    'm635dll': ('prolog', 'm635', 'logic', 'graphics'),
    'm636dll': ('src/REL/executor.c', 'ai', 'camera', 'main', 'pattern', 'score', 'sequence'),
    'm637dll': ('prolog', 'sequence', 'game'),
    'm638Dll': ('prolog', 'game', 'player', 'scheduler'),
    'm640dll': ('prolog', 'sequence', 'game'),
    'm642dll': ('startup', 'main', 'resource'),
    'm643DLL': ('prolog', 'startup', 'game', 'math'),
    'm644dll': ('prolog', 'menu', 'scene', 'camera', 'stage', 'routes', 'player'),
    'm646Dll': ('actors', 'character_motion', 'collision', 'model_attachments',
                'model_shadows', 'score_display', 'sequence', 'spatial_audio', 'target_selection'),
    'm647dll': ('main', 'game', 'activity', 'particle'),
    'm649Dll': ('prolog', 'main', 'camera', 'player', 'prop', 'effect', 'score'),
    'm650dll': ('prolog', 'sequence', 'game', 'obstacle'),
    'm651dll': ('prolog', 'm651', 'players'),
    'm656DLL': ('prolog', 'sequence', 'matrix', 'collision', 'game'),
    'm657Dll': ('m657', 'arena', 'player', 'score', 'com', 'hud'),
    'm658dll': ('main', 'gameplay', 'math_camera'),
    'm659Dll': ('camera', 'collision', 'com', 'globals', 'objects', 'player', 'scene'),
    'm660dll': ('main', 'gameplay', 'stage_setup', 'result', 'routes'),
    'm662dll': ('main', 'game', 'puzzle', 'ending'),
    'm664dll': ('setup', 'game'),
    'm665dll': ('main', 'scene', 'player', 'opponent'),
    'm666dll': ('main', 'scene'),
    'm667dll': ('startup', 'map_players_effects', 'particles_tracks_materials', 'model_sound_description'),
    'm668DLL': ('callbacks', 'data', 'geometry', 'math', 'startup'),
    'm675Dll': ('camera', 'collision', 'effects', 'gameplay', 'main', 'player', 'score'),
    'm674Dll': ('main', 'scene', 'player', 'collision', 'effects', 'score', 'targets'),
    'm676Dll': ('main', 'camera_audio', 'collision', 'effects', 'score', 'player', 'scene'),
    'm680Dll': ('prolog', 'gameplay', 'character', 'scheduler'),
}, minigame=True, extra_flags={
    "m668DLL": FABS + ["-include", "mp6_ppc_math.h"],
    "m629Dll": ["-include", "game/mg/timer.h"],
    ("m621dll", "gameplay"): HSFEX + FABS,
    ("m630dll", "game"): HSFEX,
    ("m619Dll", "player"): FABS,
    ("m635dll", "logic"): ["-include", "game/frand.h"],
    ("m633dll", "middle"): ["-include", "stdlib.h"],
})

# Minigame Mode entrance; upstream owns both code and typed data.
mdmini = Overlays({"mdminidll": ("menu_setup", "particle_effects")}, flags=[
    "-include", "stdlib.h", "-include", "string.h", "-include", "mp6_ppc_math.h", *HSFEX])

# Mini-game Tour menu. Its embedded PPC runtime comes from the executable.
mgmfree = Overlays({"mgmfreedll": ("menu", "mode_flow")}, flags=[
    "-include", "stdlib.h", "-include", "stdio.h", "-include", "game/audio.h", *HSFEX])

# Minigame instruction screen.
inst = Overlays({"instDll": ("prolog", "setup", "stage", "display", "name")}, flags=[
    "-include", "stdlib.h", "-include", "string.h", "-include", "stdint.h", *HSFEX],
    extra_flags={("instDll", "setup"): ["-include", "game/saveload.h"]})

modes = Overlays({
    "ttwarsdll": ("game", "prolog"),
    "mgmrenshodll": ("camera", "course", "main", "messages", "player", "preview", "scenery"),
    "mgmtournamentdll": ("bracket", "camera", "characters", "host", "math", "preview", "scene", "window"),
    "mdmicdll": ("effects", "mic_mode"),
    # Star Bank (mdseldll's bank entry). Its embedded PPC runtime comes from the executable.
    "mdbankdll": ("mdbank", "utility"),
    "mdsingdll": ("mdsing", "stage"),
    "mgmbattledll": ("gameplay", "main", "preview", "stage", "window"),
    "mgmbingodll": ("movie", "camera", "window", "board", "player", "model", "bingo"),
    "mgmdecathlondll": ("camera", "main", "players", "player_intro", "results", "scenery", "windows"),
}, extra_flags={
    # Calls whose headers the units don't include: HuAudFXPlay, rand8,
    # frandmod, Hu3D3Dto2D, memset and sprintf.
    "mdbankdll": ["-include", "game/audio.h", "-include", "game/main.h", "-include", "game/frand.h",
                  *HSFEX, "-include", "string.h", "-include", "stdio.h"],
})

boards = Overlays({
    "w02Dll": ("board", "prolog"),
    "w03Dll": ("board", "prolog"),
    "w04Dll": ("board", "prolog"),
    "w05Dll": ("board", "prolog"),
    "w06Dll": ("board_main", "cpu_branch"),
    "w10Dll": ("board", "prolog"),
    "w11Dll": ("world11_board", "prolog"),
    "s01Dll": ("s01", "prolog"),
    "s02Dll": ("s02",),
    "s03Dll": ("s03",),
})

support = Overlays({
    "actmanDLL": ("actman",),
    "endingdll": ("ending", "effects"),
    "meschkdll": ("meschkdll",),
    "micquizdll": ("quiz", "effects"),
    "micquizseldll": ("quiz",),
    "micquizmyokodll": ("main",),
    "micquizishidll": ("comparison", "count", "count_second", "cube", "hint_scene", "main", "memory", "quiz_mix", "selection_process", "selection_scene", "comparison_moving", "tutorial"),
    "micquizohdedll": ("main", "module", "quiz_scene"),
    # Mic mode's action game (mdmicdll's second choice: omOvlCallEx(107), subGameNo 0-2).
    "mikeactdll": ("angle", "camera", "ground_collision", "interface", "microphone_init", "model_hook_setup",
                   "module", "particle_effect", "sequence", "sound", "stage_collision", "stage_setup"),
    "miraclebookdll": ("setup", "book"),
    "motchkDll": ("motchk",),
    "openingDll": ("opening",),
    "optionDll": ("main", "option", "records", "sound_test"),
    "resultDll": ("battle_results", "particle_renderer", "player_results", "prolog", "team_results"),
    "safdll": ("saf", "saf_data"),
    "sequencedll": ("sequence",),
    "staffdll": ("staff",),
})

ALL = (minigames, mdmini, mgmfree, modes, boards, inst, support, native_cpp_overlays)  # build order
