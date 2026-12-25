"""Play every recovered minigame with computer players and check its result.

Each minigame is loaded directly with four computer players on distinct
characters and a pinned random seed. As the minigame fades out, MgSeq posts
`mg.result` (game/charman.c's mp6_mg_result_report): the winners it was
given, each player's character, and the character motion file each
player's model is playing. A run is flagged when

- a winner is not one of the four characters (a pointer or index read
  through the wrong layout),
- every player wins (the result never told anyone apart),
- some players won and others lost, yet a loser plays the motion every
  winner plays (everyone posing as winners, or nobody posing).

Minigames whose players are not charman models report -1 motions; their
poses are not compared. Minigames that never set winners (battle and DK
games rank or pay out themselves) are listed, not flagged.

    python tools/minigame_result_sweep.py [-j N] [--seeds 1,2] [m620dll ...]

Needs a release build (tools/build.py --configuration release) and the
disc (MP6_DISC_ROOT). Exits 1 when any run is flagged.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
import re
import subprocess

import minigame_exit_sweep as exit_sweep

EXE = exit_sweep.EXE
TICKS = exit_sweep.TICKS
CHARS = '0,2,4,7'  # Mario, Peach, Wario, Toad: four distinct characters
RESULT = re.compile(r'\[EVENT\] mg\.result=w=(\S+) c=(\S+) m=(\S+) num=(-?\d+)')


def run(module, seed):
    env = dict(os.environ, MP6_LAUNCHER='0', MP6_BOOT_TO='selmenu', MP6_AUTO_START_TICKS='60,150',
               MP6_TEST_LOAD_DLL=module, MP6_TEST_LOAD_DLL_HOLD='1', MP6_TICK_HZ='0', MP6_BACKGROUND_QA='1',
               MP6_TEST_ALL_COM='3', MP6_TEST_FRAND_SEED=str(seed), MP6_TEST_CHARS=CHARS,
               MP6_CRASH_VEH='1', SDL_AUDIODRIVER='dummy')
    script = f'timeout:{TICKS};waitev:ovl.start/{module};' + 'press:a;wait:30;' * 1500
    out = subprocess.run([str(EXE), str(TICKS), '--input-script', script], cwd=EXE.parent, env=env,
                         capture_output=True, text=True, encoding='utf-8', errors='replace', timeout=3600)
    return module, seed, out.stdout + out.stderr


def ints(text):
    return [int(v) for v in text.split(',')]


def judge(log):
    """(summary, problems) for one run's log."""
    found = RESULT.findall(log)
    if not found:
        return 'no result', ['never reached the fade-out']
    w, c, m, _ = found[-1]
    winners, chars, motions = ints(w), ints(c), ints(m)
    summary = f'winners={w} chars={c} motions={m}'
    if winners == [-2] * 4:
        return summary + ' (sets no winners)', []
    problems = []
    named = [x for x in winners if x >= 0]
    if any(x not in chars for x in named):
        problems.append(f'winner {named} is not a player')
    won = [ch in named for ch in chars]
    if named and all(won):
        problems.append('every player won')
    posed = [x for x in motions if x >= 0]
    if named and not all(won) and len(posed) == 4:
        win_motions = {mo for mo, w_ in zip(motions, won) if w_}
        lose_motions = {mo for mo, w_ in zip(motions, won) if not w_}
        # Winners that disagree include knocked-out players lying still
        # (Snow Brawl); only a pose every winner shares is "the" win pose.
        if len(win_motions) == 1 and win_motions <= lose_motions:
            problems.append(f'winners and losers play motion {min(win_motions)}')
    return summary, problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('modules', nargs='*')
    parser.add_argument('-j', type=int, default=2)
    parser.add_argument('--seeds', default='1,2')
    args = parser.parse_args()
    if not EXE.exists():
        raise SystemExit(f'no release build at {EXE}')
    modules = [m.lower() for m in args.modules] or exit_sweep.minigames()
    jobs = [(m, int(s)) for m in modules for s in args.seeds.split(',')]
    flagged = 0
    with ThreadPoolExecutor(args.j) as pool:
        for module, seed, log in pool.map(lambda job: run(*job), jobs):
            summary, problems = judge(log)
            if problems:
                flagged += 1
            print(f'{"FAIL" if problems else "ok  "} {module} seed {seed}: {summary}'
                  + (' | ' + ' | '.join(problems) if problems else ''), flush=True)
    print(f'{len(jobs)} run(s), {flagged} flagged')
    return 1 if flagged else 0


if __name__ == '__main__':
    raise SystemExit(main())
