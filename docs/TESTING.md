# Testing

## Test suite

After a normal build has prepared the generated headers, with `MP6_DECOMP_DIR`
pointing at the pinned decomp checkout:

```sh
python -m unittest $(ls tests/test_*.py | sed 's#/#.#;s#\.py$##')
python -m unittest setup.lib.test_setup_regressions setup.lib.test_release_android setup.lib.test_release_windows
node packaging/web/test/run.js
```

Most tests compile the real port source (or the decomp unit it patches) with a
small native harness in `tests/native/`, so they need the Zig toolchain but no
GPU or disc. `tests/integration/` holds the heavier tools that need a release
build and the disc: QA executables for boards, capsules, minigames and
widescreen scenes (`build_*_qa.py` builds one, `run_*_qa.py` drives it and keeps
the log, captures and a `result.json` under `build/`). Their exit status says
the harness ran; read `result.json` and the captures before calling a change
correct.

## Settings menu

Run the fast checks after the usual build setup. The native tests supply
explicit timestamps from 30 through 240 Hz to the production motion code.
They also exercise repeated reversals, motion opt-out, focus and page
boundaries, live preference changes, inline choices and held frame order.

```sh
python -m unittest tests.test_storybook_motion tests.test_player_settings tests.test_storybook_semantic_animation
python -m unittest tests.test_frame_thread_hold tests.test_frame_replay_batch tests.test_ao_depth_schedule tests.test_touch_controller
```

For changes to the controls, graphics or input lifecycle, run the Windows
release harness with the prepared game data and a working GPU. Set
`MP6_DISC_ROOT` if the disc cache is outside `build/disc-cache/orig/GP6E01`.
Each runner copies the harness to a fresh temporary directory, uses virtual
input and muted audio, and saves a log, `result.json` and PPM captures under
its build directory. It fails for the wrong layout, missing captures,
missing isolation, assertion failures, renderer errors or an incomplete run.

```sh
python tests/integration/build_settings_qa.py
python tests/integration/run_settings_qa.py
python tests/integration/build_settings_qa.py --touch
python tests/integration/run_settings_qa.py --touch
```

Inspect the intro, inline choices, page turns, reversal and exit. The touch
variant exercises the Android layout on Windows. For an Android frame-rate
claim, measure actual presentations on the target device. Compare visible
positions in presentation order at the selected refresh rate, including the
last frames after Back. A game FPS counter alone cannot detect an older
composited menu frame being shown out of order.

## The automation contract

Every automated run depends on one rule: **an automation launch boots the
game directly, deterministically, and identically to a build with no
launcher.** The mode decision (`mp6_launcher_decide_mode`,
`src/gx/ui/launcher_core.cpp`):

```
MP6_LAUNCHER=0                        -> automation mode (no config, no menu)
MP6_LAUNCHER=1                        -> launcher mode + menu, always
(unset) numeric tick-budget argv      -> automation mode
(unset) --input-script present        -> automation mode
(unset) MP6_AUTO_START_TICKS nonempty -> automation mode
(unset) plain interactive launch      -> launcher mode; menu unless launcher.skip
```

In automation mode `mp6_config.json` is never read, so no user setting can
change a run, and no `[LAUNCHER]` lines appear in the log.

Deterministic input:

- `MP6_AUTO_START_TICKS=60,150,3000,...`: press START on exactly those ticks.
- `--input-script "wait:180;press:start;wait:60;press:a;stick:down"`: a scripted
  session on the internal tick counter. `press`/`stick` last one tick. Implies
  unlimited ticks unless a numeric budget is also given.
- A numeric argv is the tick budget (headless default: 60).
- `MP6_BOOT_TO=<mode>` and `MP6_TEST_LOAD_DLL=<overlay>` start a scene directly
  (`MP6_TEST_LOAD_DLL_HOLD=1` keeps it running).

## Gates

1. **Both build modes compile:** `python tools/build.py && python tools/build.py --headless`.
2. **Headless log diff:** the game-flow log of `build\mp6native_headless.exe 600`
   must match a baseline captured from a known-good build:
   `python tools/ua1_logdiff.py baseline.log run.log`.
3. **Straight boot:** `build\mp6native.exe 600` logs no `[LAUNCHER]` lines.
4. **Leak gate** for anything touching allocation: `tools/leakgate.py` fits a
   slope to steady-state RSS after a 60 s warmup.

   ```sh
   python tools/leakgate.py build/mp6native_headless.exe --duration 300 --threshold-kb-min 200
   python tools/leakgate.py build/mp6native.exe --args --input-script "wait:300;press:start" \
       --duration 300 --threshold-kb-min 500 --lockfile ../.visual_test.lock
   ```

5. **Saves:** saves are Dolphin-compatible GCIs under `saves/USA/Card A/`;
   `python tools/check_save_gci.py <gci>` validates their checksums.
6. **Android:** `python tools/gate_android.py` builds both Android artifacts and
   a fresh APK and inspects its native-library manifest. On-device checks are
   manual.

Windowed runs share one lock file, `../.visual_test.lock`, so only one runs at a
time; `leakgate.py --lockfile` takes it for you. `tools/winshot.ps1` captures the
newest game window while you hold the lock.

## Widescreen scenery iteration

One command per edit of a scene's widescreen margins:

```sh
python tools/ws_iter.py m648dll --save-baseline     # once, on the unmodified tree
python tools/ws_iter.py m648dll                     # after each edit
python tools/ws_iter.py m648dll --night --at 300 1500 3400 --sizes 1120x480
```

It rebuilds the widescreen QA executable only when a source changed
(`build_widescreen_qa.py --fast` trusts files whose size and timestamps are
unchanged since its last build, so a one-file patch edit is a compile and a
relink, about 15 s; a change to an `include__*.patch` or a widely included
header still recompiles most units), then runs 640x480, 16:9 and 21:9 at the
same time, all players CPU with the random streams pinned, at the given scene
ticks or at 36 ticks spread over the whole game (`MP6_FRAME_DUMP_TICKS`). Under
`build/widescreen-qa/ws_iter/<scene>/<time>/` it writes, per tick, the left and
right margins of every wide size side by side at full resolution (yellow marks
the 4:3 boundary; `sheets/` puts as many ticks side by side as fit 1600
pixels), the wide frames, and
`report.txt`: margins flagged for black voids, flat patches beside textured
4:3 content of the same colour, and hard seams on the 4:3 boundary, worst
first, and whether every 640x480 frame is identical to the baseline. The flags
only point; look at the strips.
