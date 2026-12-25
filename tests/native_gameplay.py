"""Compile small deterministic tests against the same patched C as the game."""
from pathlib import Path
import subprocess
import tempfile

from tests.test_native_modes import function_body
from tools import apply_patches, build


ROOT = Path(__file__).resolve().parents[1]


def source(path):
    key = path[1:] if path.startswith('@include/') else 'src/' + path
    return apply_patches.generated_source(apply_patches.require_pinned_decomp(), key)


def function(path, name):
    return function_body(source(path), name)


def run_c(case, code):
    (ROOT / 'build').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ROOT / 'build') as temp:
        c, program = Path(temp) / 'check.c', Path(temp) / 'check.exe'
        c.write_text(code, encoding='utf-8')
        result = subprocess.run(
            [build.ZIG, 'cc', '-O2', '-UNDEBUG', '-Werror=unsequenced',
             '-Werror=sometimes-uninitialized', '-std=gnu11', str(c), '-o', str(program)],
            text=True, capture_output=True, timeout=120)
        case.assertEqual(result.returncode, 0, result.stderr)
        result = subprocess.run([str(program)], text=True, capture_output=True, timeout=10)
        case.assertEqual(result.returncode, 0, result.stdout + result.stderr)
