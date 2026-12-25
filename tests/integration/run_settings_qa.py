"""Run the hidden Windows settings harness against isolated preferences and saves."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tests.integration.background_qa import background_process_flags, isolate_background
from tests.integration.run_title_qa import errors_in_log

CAPTURES = (
    'native-picture', 'native-sound', 'native-inline-choice', 'native-controls',
    'native-game', 'native-extras', 'native-landscape', 'native-intro-book',
    'native-outro', 'native-reversed-open', 'launcher-linked',
)


def run(binary, result, disc, layout, seconds):
    result.mkdir(parents=True, exist_ok=False)
    for folder in ('saves', 'prefs', 'cache'):
        (result / folder).mkdir()
    env = {key: value for key, value in os.environ.items() if not key.startswith(('MP6_', 'QA_'))}
    env.update(MP6_DISC_ROOT=str(disc), MP6_LAUNCHER='1', MP6_WINDOW_SIZE='1280x720',
               MP6_QA_USER_PATH=str(result / 'prefs'), MP6_GPU_CACHE_PATH=str(result / 'cache'),
               MP6_SAVE_DIR=str(result / 'saves'))
    isolate_background(env, binary)
    log = result / 'game.log'
    # Portable settings go beside the executable. Never run in a player's
    # installation or carry old preferences into a second run.
    with tempfile.TemporaryDirectory(dir=result) as isolated:
        app = Path(isolated)
        for file in (binary, *binary.parent.glob('*.dll')):
            shutil.copy2(file, app / file.name)
        shutil.copytree(binary.parent / 'res', app / 'res')
        command = [str(app / binary.name), '100', '--input-script', 'timeout:4500;wait:2100']
        with log.open('xb') as stream:
            try:
                proc = subprocess.run(command, cwd=result, env=env, timeout=seconds,
                                      creationflags=background_process_flags(),
                                      stdout=stream, stderr=subprocess.STDOUT)
                exit_code = proc.returncode
            except subprocess.TimeoutExpired:
                exit_code = 'timeout'

    output = log.read_text(encoding='utf-8', errors='replace')
    errors = errors_in_log(output)
    if exit_code != 0:
        errors.append(f'process exit {exit_code}')
    for required in ('verified hidden=1 input-subsystems=0', f'[SETTINGS-QA] layout={layout}',
                     '[SETTINGS-QA] COMPLETE'):
        if required not in output:
            errors.append(f'missing {required}')
    errors.extend(line for line in output.splitlines() if '[SETTINGS-QA] FAIL' in line)
    for name in CAPTURES:
        file = result / (name + '.ppm')
        if not file.is_file() or file.stat().st_size < 32:
            errors.append(f'missing or empty capture {file.name}')
    report = dict(layout=layout, executable=hashlib.sha256(binary.read_bytes()).hexdigest(),
                  passed=output.count('[SETTINGS-QA] PASS'), captures=len(list(result.glob('*.ppm'))),
                  timing=[s for s in output.splitlines() if '[SETTINGS-PERF]' in s],
                  exit=exit_code, errors=errors)
    (result / 'result.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f"{layout}  {report['passed']} checks passed, {report['captures']} captures in {result}")
    if errors:
        print('\n'.join(errors[:10]), file=sys.stderr)
    return int(bool(errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--touch', action='store_true', help='exercise the Android menu layout on the host')
    parser.add_argument('--exe', type=Path, help='a custom build_settings_qa.py executable')
    parser.add_argument('--seconds', type=int, default=180)
    args = parser.parse_args()
    folder = ROOT / 'build' / ('settings-qa-touch' if args.touch else 'settings-qa')
    binary = (args.exe or folder / 'release/mp6native.exe').resolve()
    disc = Path(os.environ.get('MP6_DISC_ROOT', ROOT / 'build/disc-cache/orig/GP6E01')).resolve()
    if not binary.is_file() or b'[SETTINGS-QA] COMPLETE' not in binary.read_bytes():
        parser.error(f'build the settings harness first, expected a QA executable at {binary}')
    if not disc.is_dir():
        parser.error(f'set MP6_DISC_ROOT to the prepared disc cache, missing {disc}')
    if args.seconds <= 0:
        parser.error('--seconds must be positive')
    folder.mkdir(parents=True, exist_ok=True)
    result = Path(tempfile.mkdtemp(prefix='run-', dir=folder)) / 'captures'
    return run(binary, result, disc, 'touch' if args.touch else 'desktop', args.seconds)


if __name__ == '__main__':
    sys.exit(main())
