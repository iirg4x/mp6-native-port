"""Port fixes must not turn a signed result test into an unsigned one.

Recovered callers often declare a function with another return type than its
definition (`s32 fn_1_1018(u32)` against `u32 fn_1_1018(u32)`). Making the
declaration match is harmless for the call, but a caller that tested the
result as signed (`fn_1_1018(id) > 0`) now compares unsigned, and a -1
("lost") passes. Trap Ease Artist and Snow Brawl played everyone's win
animation this way. A port patch that flips a return type from signed to
unsigned must keep each such comparison signed with a cast.
"""
from pathlib import Path
import re
import unittest

from tools import apply_patches

ROOT = Path(__file__).resolve().parents[1]

PROTOTYPE = re.compile(r"^(?:extern\s+|static\s+)*(?P<type>[A-Za-z_][\w ]*?)\s+(?P<name>\w+)\s*\([^;{]*\)\s*[;{]?\s*$")
SIGNED = {"s32": "32", "int": "32", "signed int": "32", "s16": "16", "short": "16", "s8": "8", "signed char": "8"}
UNSIGNED = {"u32": "32", "unsigned int": "32", "unsigned": "32", "u16": "16", "unsigned short": "16",
            "u8": "8", "unsigned char": "8"}


def unsigned_flips(patch_text):
    """Function names whose return type a patch changed from signed to unsigned."""
    removed, flips = {}, set()
    for line in patch_text.splitlines():
        if line.startswith("@@"):
            removed = {}
        elif line.startswith("-") and not line.startswith("---"):
            m = PROTOTYPE.match(line[1:].strip())
            if m and m["type"] in SIGNED:
                removed[m["name"]] = SIGNED[m["type"]]
        elif line.startswith("+") and not line.startswith("+++"):
            m = PROTOTYPE.match(line[1:].strip())
            if m and UNSIGNED.get(m["type"]) and removed.get(m["name"]) == UNSIGNED[m["type"]]:
                flips.add(m["name"])
    return flips


def signed_tests(source, name):
    """Lines that test `name(...)`'s result against zero without a signed cast."""
    call = re.compile(rf"(\([su](?:8|16|32)\)\s*)?\b{re.escape(name)}\s*\(([^()]|\([^()]*\))*\)\s*(<=|>=|<|>)\s*0\b")
    return [source.count("\n", 0, m.start()) + 1 for m in call.finditer(source)
            if not (m.group(1) or "").startswith("(s")]


def patched_sources(decomp):
    for path in sorted((decomp / "src").rglob("*.c")):
        relative = path.relative_to(decomp).as_posix()
        source = path.read_text(encoding="utf-8", errors="replace")
        patch = ROOT / "compat/decomp" / (relative.replace('/', '__') + ".patch")
        text = patch.read_text(encoding="utf-8") if patch.exists() else ""
        if text:
            source = apply_patches.apply_unified_diff(source, text, relative)
        yield relative, source, text


class NativeSignedness(unittest.TestCase):
    def test_detector_catches_the_trap_ease_artist_flip(self):
        patch = "@@ -605 +605 @@\n-s32 fn_1_1018(u32 playerId);\n+u32 fn_1_1018(u32 playerId);\n"
        self.assertEqual(unsigned_flips(patch), {"fn_1_1018"})
        source = "x;\nif (fn_1_1018(state->playerId) > 0) {}\nif ((s32)fn_1_1018(a) > 0) {}\n"
        self.assertEqual(signed_tests(source, "fn_1_1018"), [2])

    def test_flipped_results_are_still_tested_signed(self):
        decomp = Path(apply_patches.require_pinned_decomp())
        units = list(patched_sources(decomp))
        for relative, _source, text in units:
            module = relative.rsplit("/", 1)[0]
            for name in unsigned_flips(text):
                hits = [(other, line) for other, source, _ in units if other.rsplit("/", 1)[0] == module
                        for line in signed_tests(source, name)]
                with self.subTest(function=name, patch=relative):
                    self.assertEqual(hits, [], "cast the result to its signed type where it is compared")


if __name__ == "__main__":
    unittest.main()
