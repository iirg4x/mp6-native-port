"""Check that every overlay the game calls is native, and start the Star Bank."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root / 'tools'))
import build

def run(module, banner):
    with tempfile.TemporaryDirectory(prefix='overlay-route-', dir=root / 'build') as run_dir:
        env = {k: v for k, v in os.environ.items() if not k.startswith('MP6_')}
        env.update(MP6_LAUNCHER='0', MP6_TICK_HZ='0', MP6_TEST_LOAD_DLL=module,
                   MP6_BOOT_TO='mdsel',
                   MP6_DISC_ROOT=str(root / 'build/disc-cache/orig/GP6E01'))
        log = root / 'build' / f'overlay-route-{module}.log'
        with log.open('w') as out:
            result = subprocess.run([str(root / 'build/release-headless/mp6native_headless.exe'),
                                     '10000000', '--input-script',
                                     'period:30;timeout:9900000;pressuntil:start/ovl.start/mdseldll'],
                                    cwd=run_dir, env=env,
                                    stdout=out, stderr=subprocess.STDOUT, timeout=30)
        text = log.read_text(errors='replace')
        lines = [s for s in text.splitlines() if 'ovl.start' in s or 'dll.bound' in s or 'FATAL' in s]
        print(module, 'exit', result.returncode, '\n' + '\n'.join(lines))
        assert result.returncode == 0, str(log)
        assert f'[EVENT] ovl.start={module} ' in text, 'No requested overlay started: ' + str(log)
        assert banner in text, 'The module never set itself up: ' + str(log)
        assert 'FATAL' not in text, str(log)
        return module

if __name__ == '__main__':
    decomp = Path(build.DECOMP)
    table = (decomp / 'include/ovl_table.h').read_text(encoding='utf-8')
    native = {Path(rel).parts[2].lower() for rel, _ in build.native_rel_sources()
              if rel.startswith('src/REL/') and len(Path(rel).parts) > 3}
    bridge = (root / 'src/os/dll_bridge.c').read_text(encoding='utf-8').lower()
    called = set()
    for path in (decomp / 'src').rglob('*.c'):
        called.update(name.lower() for name in re.findall(r'\bDLL_(\w+)', path.read_text(encoding='utf-8', errors='replace')))
    missing = [name.lower() for name in re.findall(r'^DLL\((\w+)\)', table, re.M)
               if name.lower() in called and name.lower() not in native
               and f'"dll/{name.lower()}.rel"' not in bridge]
    if missing:
        raise SystemExit('Overlays the game calls with no native build: ' + ', '.join(missing))
    print('Every overlay the game calls has a native build.')
    print('Star Bank started natively:', run('mdbankdll', 'MARIO PARTY 6 :: STAR BANK'))
