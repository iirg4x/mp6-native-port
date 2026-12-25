# Debugging toolkit

Everything here is opt-in (env-gated or a standalone tool) and costs
nothing when unset. All of it works on automation runs (see TESTING.md
for the automation contract and input scripting).

## Crash reporting (always on)

Unhandled faults print a symbolized backtrace (dbghelp on Windows,
dladdr + best-effort backtrace on Android) before the process dies. The
Windows build relies on the fixed image base + the PDB next to the exe;
addresses in any log can also be resolved after the fact with
`mp6_symbolize_addr`'s recipe. `[MP6-CRASH]` lines are the marker.

A fault on a coroutine stack (game processes run on them) never reaches the
Windows unhandled-exception filter: the process exits silently. Run with
`MP6_CRASH_VEH=1` to report it from a vectored handler instead. It is opt-in
because a vectored handler also sees exceptions drivers raise and handle.

Windows **release** builds are GUI applications: double-clicking the game does
not create a console. Ordinary launches write diagnostics, including crash
stderr, to `logs/mp6.log` under the working directory; the preceding session is
kept as `logs/mp6.previous.log`. The local `build/Play MP6.lnk` uses `build` as
its working directory, so its log is `build/logs/mp6.log` and the existing
`build/saves` card stays in use. Explicitly redirected stdout/stderr remain
owned by the caller, so scripted tests still capture their normal output.
Debug and headless builds remain console applications.

### Title replay regression

`tests/integration/build_title_qa.py` builds an isolated, observation-only test
binary from the port-patched sources. `run_title_qa.py --name NAME` lets the
intro replay twice, presses Start at the third title, and requires file select
to run for another 600 ticks. `--visits 20` checks a longer headless soak; add
`--windowed` to both commands for real rendering (`--capture` on the runner
records the file-select transition). Runs have separate saves/config/cache in
`build/title-qa-runs/NAME`; the probes never enter production builds.

## Stat commands

The console supports `stat profiler`, `stat unit`, `stat fps`, `stat scenerendering`, `stat game`,
`stat gpu`, `stat memory`, `stat audio`, and `stat board`. Each command toggles its
panel; `stat none` hides them all. Type `stat ` to browse the full suggestion list.
Scroll it and tap a name to complete the command, then press Enter to run it.
Up/Down and Tab also work; matches are no longer cut off after the eighth entry.

Console input must accept IME text without a preceding keydown. Only the printable
backtick toggle suppresses its following text event; Enter, F9, Tab and navigation
keys must not discard the next soft-keyboard text commit.

## GPU timing overlay

`stat gpu` shows hardware timestamps in Release builds when the graphics driver
supports timestamp queries. It lists average/maximum milliseconds over the last
120 completed samples, including GTAO, its blur passes, depth snapshots and the
combined presentation/touch-overlay pass. `stat unit` uses the same GPU span.

`GPU span` runs from the first timed render pass to the last. `Between passes`
is the time within that span not covered by a timed pass; neither row measures
CPU work, the full display interval or time waiting for presentation. Unsupported
drivers report unavailable instead of substituting CPU timings.

Sampling is enabled only while `stat gpu` or `stat unit` is active. Readback is
asynchronous with a bounded queue: a busy queue drops a sample instead of waiting
for the GPU. `MP6_GPU_TIMINGS=1` also enables sampling and periodically logs real
pass timings for automated runs.

On touch screens, tap the console's Close button or the upper-left X to return
to play. Closing the console preserves enabled stat panels. `clear` removes
both console output and all stat panels; `clear log` clears only the text, and
`clear stats` (or `stat none`) hides only the panels. These commands leave the
console input open and do not reset game settings.

## Performance profiling

Turn on **Performance Profiler** under **Settings → Picture → Motion**, or enter
`stat profiler` in the developer console. For a recording, enter
`perf start perf/`, play the scene, then enter `perf stop`. The console
prints the capture path. From the project directory, use `tools/perf.py` to
inspect recordings or launch a repeatable scene.

```sh
python tools/perf.py run m648dll --label before     # a minigame, played by the CPU to its end
python tools/perf.py run w01dll --ticks 3600        # a minute of a board
python tools/perf.py run m648dll --sample --unlocked --size 1920x1080 --env MP6_ENH_AMBIENT_OCCLUSION=2
python tools/perf.py report build/perf/m648dll/before.mp6perf --chart before.png
python tools/perf.py compare build/perf/m648dll/before.mp6perf build/perf/m648dll/after.mp6perf
python tools/perf.py trace build/perf/m648dll/before.mp6perf before.json
python tools/perf.py hitches build/perf/play-20261113-162343.mp6perf   # a whole play session
```

The **frame budget** follows display refresh with Unlocked FPS enabled, and
the tick interval otherwise. A presentation hitch is a gap greater than 1.5
frame budgets between successful surface presents. A simulation hitch uses
the game's tick budget, normally 16.7 ms even on a 240 Hz display. Present
times measure when the graphics API returned. The display can queue those
frames for a later refresh. **Motion error** compares the change in game time
between frames with the measured interval between their presents.

Open the JSON exported by `trace` in Perfetto. Each submission has a sequence
number shared by the game tick, original or interpolated frame, worker interval,
GPU sample and surface present. The worker interval includes waits and driver
calls. GPU counters contain hardware-measured durations attached to the
submission's host timestamp. A native DXR job can run during the interval
between WebGPU passes, so its acceleration structure and ray dispatch times
are reported separately. Ray dispatch includes building the optional visibility
grid that skips shadow and AO rays on open surfaces. The report gives the measured frame coverage. A
busy query ring, unavailable timestamps or work still in flight at capture
stop can leave frames without GPU measurements. Older captures remain readable.

`run` starts the release build straight into the scene, 60 ticks a second
(`--free-run` for as fast as it goes), silent, with a capture of just that
scene under `build/perf/<scene>/`, and prints the report: frame time and tick
CPU as average, median, 95th and 99th percentile and worst (with vsync on,
frame time is how many refreshes each frame stayed on screen: the swap chain
is FIFO, so when Present returned is not when the frame was shown; that
jitter is the separate `present calls` line); 1% and 0.1% lows; late frames; the
tick split into the game's processes, its drawing, handing the frame to the
renderer, sealing it for Unlocked FPS and post-retrace work; idle time left per
tick; draw calls; GPU pass timestamps; the longest hitches, each with its
cause; the heaviest processes; and with `--sample` the hottest functions on
the game thread and the render worker. The first 120 ticks of the scene
(`--skip`) are reported on one line of their own: loading and first-use shader
builds live there. `compare` puts two captures side by side and marks what
moved by 5% or more; run to run a few percent is noise, so repeat a run before
trusting a small difference. `--chart` draws tick CPU and frame time over the
scene.

**A play session.** `build/Play MP6 profiled.cmd` (local, like the `Play MP6`
shortcut: same saves and settings) starts the game with `MP6_PERF=perf/` and
`MP6_PERF_SAMPLE=2`, which writes `build/perf/play-<time>.mp6perf` for as long
as the game runs, flushed every
ten seconds so a crash keeps all but the last of them. `perf.py hitches` then
lists every scene with its frame rate, 1% low and late frames a minute, the
causes ranked by the time they cost, and the longest hitches. A cause is
worked out from what the capture holds for each hitch: pipelines (shaders)
built in those ticks, the tick's slices and heaviest process, and what the
game thread and the render worker were sampled doing inside it. The sampler
keeps the last several minutes of both threads in a ring and names its samples
on its own thread, so it costs the game thread nothing; a rehearsal with and
without it showed no difference in late frames. A sample inside the OS or a
graphics library is named by the call and the libraries it came through, e.g.
`[win32u.dll NtGdiDdDDICreateAllocation] <- D3D12Core.dll <- nvwgf2umx.dll`
(the renderer creating GPU memory). Run one copy of the game at a time: a
second one, even with a hidden window, shares the GPU and shows up as stalls.

The capture itself is `MP6_PERF=<file or folder/>` (`include/mp6_perf.h` lists
its records) and works on any launch. `perf start` and `perf stop` in the
console do the same on Windows or Android, writing into the game's working
folder (on Android the app's base folder). A headless capture measures game
processes. On Windows, `MP6_PERF_SAMPLE=1` can also sample the headless game
thread. GPU and presentation measurements require a windowed renderer.

### Measuring a 240 Hz target

Circuit Maximus (`m606dll`) plays sound 25 when the race starts. Align to that
event and skip the next 60 simulation ticks so every run measures the same
part of the race. Keep the capture and its companion game log together.

```sh
python tools/perf.py target build/perf/m606dll/240hz/baseline-a.mp6perf --scene m606dll --after-event se.play=25 --skip 60 --window-ticks 600
```

To measure what a renderer option costs, replay the reference with one change.
The following command measures RT ambient occlusion with RT lighting and DLAA
enabled in both cases. It warms both configurations, then reverses their order
between repetitions. Each launch gets isolated preferences and uses a fixed
game seed. Use `--case-exe NAME PATH` to benchmark a different game build at
the same recorded settings.

```sh
python tools/perf.py probe build/perf/m606dll/240hz/baseline-a.mp6perf --exe build/perf/runtime/mp6native.exe --free-aspect --case without-rtao MP6_RT_AO=0 --after-event se.play=25 --skip 60 --window-ticks 600 --repeats 3
```

`target` reports elapsed time between successful surface presents, the slowest
rolling second, and duplicate or backward game poses. These timestamps come
from the present API. For interpolated rendering, it also reports the p95
interval within a simulation tick and across tick boundaries. This uses the
submission tick recorded for each consecutive pair of presents. Monitor
scanout has its own timing. Use `--trial NAME FILE`
to compare captures, and `--json PATH` to save the per-run measurements. GPU
timestamps distinguish ray dispatch and acceleration-structure work. Capturing
with `--gpu-passes` also resolves the gaps between individual WebGPU passes.
Native RT runs inside those gaps on the shared D3D12 queue, so adding the gap
and DXR times would count that work twice. For slot waits, camera-job counts
and command recording, add `--env MP6_RT_INTEROP_PROFILE=1` to `perf.py run`.
Those CPU counters cover the helper context from initialization to shutdown.

### CPU stacks and GPU pass timelines on PC

From the port root, start the game with CPU stack sampling and hardware GPU
timestamps. Play normally and quit to finish the recording.

```sh
python tools/perf.py run play --profile
```

For a repeatable 900-tick capture of Circuit Maximus, use its overlay ID.

```sh
python tools/perf.py run m606dll --profile --unlocked --ticks 900
```

The tool prints the files under `build/perf/play/` or `build/perf/m606dll/`. Use `--label NAME` for
a fresh named capture and `--exe PATH` to select a particular build. Detailed
captures prefer `build/perf/runtime/mp6native.exe` when present and otherwise
use the release build. The game runs from the selected executable's directory.
For interactive captures, choose the lighting, AO and display settings you
want to measure in that build's launcher. Keep its matching PDB alongside the
executable.

| Output | What to inspect |
| --- | --- |
| `*.speedscope.json` | Open in speedscope. Select **Game thread** or **Render worker** and use **Left Heavy** for hot call paths. Each sample has equal weight. A stack in a wait or driver call means the thread was observed there. |
| `*.trace.json` | Open in Perfetto to inspect game ticks, submissions, render-worker intervals and presents on the host clock. Select a submission for its WebGPU totals and measured DXR acceleration-structure and ray-dispatch durations. |
| `*.gpu.json` | Open in Perfetto to inspect individual WebGPU passes on the device clock. Each interval retains the hardware start and duration, including repeated pass names. Overlapping intervals occupy separate display rows. Match `submission_id` to the host trace for the same frame. |
| `*.mp6perf` | Reopen the original capture with `report`, `hitches` or `compare`. The report shows GPU query coverage and dropped samples. |

The device timeline starts at the first recorded GPU pass. CPU and device
clocks have independent origins. Native DXR timings are available per
submission on the host trace. To collect just the GPU detail, use
`run ... --gpu-passes`. To re-export it from a detailed recording, use
`python tools/perf.py trace INPUT.mp6perf OUTPUT.json --gpu`. The Windows CPU
sampler retains up to 524,288 samples across both threads and logs a warning if
a long capture exceeds that window. Use a separate, ordinary capture for FPS
comparisons so stack sampling and trace output do not affect the baseline.

The offline viewers on this checkout are
`build/dev-tools/speedscope-1.25.0/index.html` and
`build/dev-tools/perfetto-ui-v59.1/`. Open the speedscope HTML directly. To
serve Perfetto locally, run the following command from the port root, open
`http://127.0.0.1:8765/`, and choose **Open trace file**. The trace processor
in `build/dev-tools/perfetto-v59.1/` can query the same files using SQL.
Other checkouts can use the official viewers. [speedscope](https://www.speedscope.app/) · [Perfetto](https://ui.perfetto.dev/)

```sh
python -m http.server 8765 --bind 127.0.0.1 --directory build/dev-tools/perfetto-ui-v59.1
```

For system-wide CPU sampling and GPU scheduling on a shared ETW clock, add
`--etw` from an Administrator terminal. Open the resulting `.etl` in Windows
Performance Analyzer, filter to `mp6native.exe`, and inspect **CPU Usage
(Sampled)** by thread and stack alongside **GPU Utilization**. This records
from process launch through exit and can include activity from other processes
on the machine. The default `--profile` workflow runs as a normal user.
[Windows Performance Toolkit](https://learn.microsoft.com/en-us/windows-hardware/test/wpt/)

## Frame/GX inspection

- **framescope** — `MP6_FRAMESCOPE=N` captures the N-th frame's complete
  GX configuration trace (TEV inputs/ops/order, kColors, swap tables,
  texture/TLUT loads, blend/z modes, EFB copies), one line per call,
  tagged with the per-frame draw index; written to
  `build/framescope.txt` (`MP6_FRAMESCOPE_OUT=path` overrides).
  `MP6_FRAMESCOPE_TEXDUMP=1` additionally dumps each texture/TLUT bound
  during the armed frame as raw `.bin`s for offline decoding.
- **gc_tex_decode** — `python tools/gc_tex_decode.py` turns dumped
  GameCube texture data (tiled formats, CI+TLUT) into PNGs. Remember:
  TLUT bytes on disk/in dumps are big-endian and must be decoded as
  such — swapping them host-side inverts alpha.
- **draw census** — `MP6_DIAG_DRAWCOUNT=1` prints the previous frame's
  total draw count once per second (find a sane bisect upper bound).
- **draw bisect** — `MP6_SKIP_DRAWS="lo-hi"` hides per-frame draw
  indices lo..hi (zero-area scissor around the real calls, so FIFO
  bookkeeping is untouched). Binary-search which draw paints a given
  pixel; `[MP6-DRAWBISECT]` lines name the call sites.
- **arrayprobe** — `MP6_ARRAYPROBE=1` logs every GXSetArray bind
  (registry vs learned-size vs zero path), learned-size grows, and
  display-list recording brackets; flags any bind injected INTO a DL
  (`<-- INJECTED-INTO-DL`), which poisons every replay of that list.
- **DL/face validation** — `MP6_DL_DUMP` is dual-purpose: any value
  arms the HSF face-index sweep at parse time (`src/hsf/`,
  out-of-range vertex/index detection); `MP6_DL_DUMP=<object-name>`
  additionally dumps that one named object's parsed faces, vertex/st
  arrays, and material vertex-descriptor flags to
  `build/dldump_<name>.txt` at DL-build time. Comparing the two catches
  "bad source bytes" (both dumps agree, already wrong at parse) vs a
  "heap stomp between parse and build" (they disagree).
- **object/model draw census** — `MP6_DRAW_CENSUS=<tick>` (two ticks
  from there) dumps Hu3DExec's per-model routing decisions (layer,
  camera, attr bits, skip reasons); `MP6_DRAW_CENSUS_OBJ=<tick>` is the
  per-object companion, walking each Hu3DDraw tree to show which
  objects were visited, skipped, deferred to the XLU sort, or drawn.
  Useful when a model never reaches a single GX call and framescope has
  nothing to show.
- **decode guard** — `MP6_DECODE_GUARD=1` logs every `HuDecodeData`
  call (type, destination range, expected vs. actual bytes written, a
  leftover-size underflow check, and an output checksum) to catch a
  decompression overrun stomping a neighboring heap block, or
  non-deterministic decode output between runs.
- **object-manager census** — `MP6_OM_CENSUS=1` makes `omMain`'s
  per-overlay object walk auditable: every add/delete, every stat-bit
  transition with its symbolized caller, per-object walk verdicts
  logged on change, and a heartbeat every 600 passes.

## Memory

- **RSS watchdog** (always on) — the process samples its own RSS every
  ~600 ticks and aborts loudly past `MP6_RSS_CAP_MB` (default 4096).
- **alloc census** — `MP6_ALLOC_CENSUS_START_TICK=<tick>` arms, from
  that tick on: a per-heap used-bytes/block-count summary every 60
  ticks for all five HuMem heaps, plus a symbolized per-call trace of
  every HuMemDirect{Malloc,MallocNum,Free,FreeNum} (budget-capped), and
  a tagged-block walk before/after every bulk free. The tool for
  "which heap grows, and who allocates into it".
- **coro pool stats** — `MP6_CORO_DEBUG=1` prints the coroutine pool
  layout at boot and peak slot concurrency at exit.
- **leak gate** — `tools/leakgate.py`, the acceptance harness (see
  TESTING.md for thresholds and the lockfile protocol).

## Audio

- **WAV capture** — `MP6_AUDIO_WAV_DUMP=<path.wav>` writes the final
  mix from the audio callback for offline inspection.
- **selftests** — `MP6_AUDIO_SELFTEST_SE / _STREAMS / _GROUPS / _FADE`
  run one-shot bring-up checks of the respective mixer paths.
- **stress hooks** — `MP6_AUDIO_LEAKTEST_SE / _STREAM / _GRPSWAP` spin
  background threads hammering play/stop/group-swap paths for leak
  soaks.

## Input / session driving

- **input script** — `--input-script "wait:N;press:X;stick:D"` (see
  TESTING.md for full syntax); `[TEST]` lines confirm parsing.
- **scheduled START presses** — `MP6_AUTO_START_TICKS=a,b,c`.
- **screenshots** — `tools/winshot.ps1 [-Process name] [-Out path.png]`
  (defaults: `mp6native`, `build\winshot.png`) captures the most-recently-
  started matching window via `PrintWindow`; see TESTING.md's lockfile
  protocol for why this is only safe with a single windowed run active.
- **forced overlay load** — `MP6_TEST_LOAD_DLL=m601Dll` loads that overlay
  through the real DVDOpen→OSLink→prolog path once the boot overlay has
  finished (`MP6_BOOT_TO=mdsel` gets there quickly; `MP6_TEST_LOAD_DLL_HOLD=1`
  keeps it loaded).

## Environment variable inventory

Boot/game behavior:

| var | values | effect |
|---|---|---|
| `MP6_LAUNCHER` | `0`/`1` | force automation mode / force the launcher menu (see TESTING.md) |
| `MP6_AUTO_START_TICKS` | tick list | inject PAD START on those ticks |
| `MP6_TICK_HZ` | float, `0` | tick throttle rate (default 60; 0 = free-run/vsync-paced) |
| `MP6_HOST_BASE` | path | Android: base dir for disc/saves/pref (set by the shell) |
| `MP6_HSF_STUB` | `1` | inert HSF loader stub (isolate deserializer vs consumer bugs) |
| `MP6_FREE_ASPECT` | `1` | disable the 4:3 resize constraint + letterboxed present |
| `MP6_RSS_CAP_MB` | MB | RSS watchdog abort cap (default 4096) |
| `MP6_LOAD_STATE` | path | load this savestate once booted (at tick 60, or `MP6_SAVESTATE_LOAD_AT_TICK`) |
| `MP6_POWER_ON_PATH` | path | where the power-on image soft reset (Start + X + B) reboots from; automation runs take one only when this is set (interactive: the pref dir) |

Diagnostics (all default-off):

| var | values | effect |
|---|---|---|
| `MP6_FRAMESCOPE` | frame N | capture frame N's GX call trace |
| `MP6_FRAMESCOPE_OUT` | path | framescope output override |
| `MP6_FRAMESCOPE_TEXDUMP` | `1` | dump textures/TLUTs bound in the armed frame |
| `MP6_DIAG_DRAWCOUNT` | `1` | per-frame draw-count line, 1/s |
| `MP6_SKIP_DRAWS` | `lo-hi` | hide that per-frame draw-index range |
| `MP6_ARRAYPROBE` | `1` | GXSetArray bind/grow/DL-recording probe |
| `MP6_DL_DUMP` | any / object name | HSF face-index validation sweep; a name additionally dumps that object's DL-build data |
| `MP6_HSF_VERBOSE` | any | per-model HSF load census lines (`[HSF] loaded ...`, deform sections, bound shape meshes, matrix palette and mapAttr sizes) |
| `MP6_HEAP_CHECK` | `1` | walk the five HuMem heaps after every tick and report the first broken block header (`[MP6-HEAP] heap N broken after tick T: ...`), naming the block before it -- the allocation that overran. Slow. `tools/minigame_exit_sweep.py` plays every recovered minigame to its exit with it on |
| `MP6_DECODE_AHEAD_DEBUG` | set | per tick: decode-ahead hits and misses with each miss's reason; on the web also the idle-time line every 60 ticks (`idle calls= jobs= pending= queued= held= rate=decode/copy ns per KB`) |
| `MP6_HSF_AHEAD_VERIFY` | `1` | re-run the model input check on the game thread whenever the loader reuses the one decode-ahead's worker ran, and report any difference (`[HSF] decode-ahead preflight MISMATCH`) |
| `MP6_HSF_PROFILE` | `1` | with `MP6_LOAD_TRACE=1`: model-loader time per stage (`[MP6-HSF] stages ...`) after each `[MP6-LOAD]` line |
| `MP6_DRAW_CENSUS` | tick | per-model Hu3DExec routing/skip census |
| `MP6_DRAW_CENSUS_OBJ` | tick | per-object Hu3DDraw tree-walk census |
| `MP6_DECODE_GUARD` | `1` | HuDecodeData overrun/checksum guard |
| `MP6_OM_CENSUS` | `1` | object-manager (omMain) walk census |
| `MP6_ALLOC_CENSUS_START_TICK` | tick | all-heap census + symbolized alloc trace |
| `MP6_CORO_DEBUG` | `1` | coroutine pool boot/exit stats |
| `MP6_TICK_RATE_LOG` | `1` | measured tick rate + scheduler lateness, 1/5s |
| `MP6_PERF` | file or folder/ | performance capture for `tools/perf.py` (a folder gets `play-<time>.mp6perf`) |
| `MP6_PERF_SCENE` | overlay | capture only that scene and end the run when it ends |
| `MP6_PERF_TICKS` | n | end the run n ticks after the capture started |
| `MP6_PERF_SAMPLE` | `1`/`2` | Windows: sample the game thread (2: and the render worker) into the capture |
| `MP6_PERF_GPU` | `0` | leave GPU pass timestamps out of the capture |
| `MP6_SAMPLE_PROFILE` | `a-b` | sample the game thread for ticks a to b, report at exit (`MP6_SAMPLE_THREAD=render` for the render worker) |
| `MP6_AUDIO_WAV_DUMP` | path | capture the audio mix to WAV |
| `MP6_AUDIO_SELFTEST_SE/_STREAMS/_GROUPS/_FADE` | `1` | one-shot audio selftests |
| `MP6_AUDIO_LEAKTEST_SE/_STREAM/_GRPSWAP` | `1` | audio stress threads for leak soaks |

Test-only hooks:

| var | values | effect |
|---|---|---|
| `MP6_TEST_LOAD_DLL` | name | load that overlay through the real loader path |
| `MP6_TEST_LOAD_DLL_HOLD` | `1` | keep the test-loaded stub resident |
| `MP6_LAUNCH_HIGH_TEST` | `1` | Android: plain dlopen at a high address — the image-low boot assert must FATAL (negative test) |

(On Android, `MP6_NAME=VALUE` pairs passed as activity args are exported
into the environment before boot, so all of the above work via
`adb shell am start ... --es args "MP6_...=..."`.)
