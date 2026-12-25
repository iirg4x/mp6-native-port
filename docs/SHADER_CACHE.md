# Shader (pipeline) cache

One mechanism, in Aurora's `lib/gfx/pipeline_cache.cpp`
(`third_party/aurora/`, formerly patch 0088), builds and keeps
the game's shaders on every platform: the PC app, the native
Android APK and the iPhone/web PWA. It replaces three separate pieces:
Aurora's boot-time "prewarm everything ever seen" cache, the web branch's
per-scene shader lists (wasm-pwa `0086-scene-pipeline-sets`) and the AO
pipeline prewarm (ao-mobile, "build its pipelines on the first AO-enabled
frame").

A WebGPU render pipeline is a compiled shader plus its fixed state. Building
one costs 1-3 ms when the backend has the compiled result cached, and
40-110 ms when it doesn't (PC D3D12/DXC and Galaxy S22+ Vulkan, measured
below). A draw that needs a pipeline nobody has built yet waits for it,
which is a hitch in the middle of play.

## How it works

**Keys.** Every pipeline is keyed by an xxh3 hash of its complete POD config:
the GX shader config (TEV stages, texture/vertex layout), blend, depth, cull,
polygon offset and sample count. Clear and RmlUi pipelines are keyed the same
way. Port-side renderers register a *pipeline type* (`gfx::register_pipeline_type`,
a pure function from a small POD key to a pipeline) and get the same caching;
ambient occlusion uses this (`src/gx/ambient_occlusion.cpp`,
`create_cached_pipeline`).

**Scenes.** The game names the scene it is loading:
`src/os/dll_bridge.c` calls `aurora_set_pipeline_scene(omcurovl)` when an
overlay links (the boot, menus, each board and minigame). Every pipeline a
scene draws is recorded against it, with how many frames into the scene it was
first used and whether it drew to the main render target.

**Persistence.** `pipeline_cache.db` under the graphics cache folder holds the
configs (zlib-compressed, ~170 bytes each instead of ~2.8 KB) and the scene
sets. It holds keys only, never shader source or binaries. Compiled binaries
are the backend's job: Dawn's blob cache (`dawn_cache.db`, D3D12/Vulkan/Metal)
on native builds and the browser's own shader cache on the web. On the web
the cache folder is the IndexedDB-backed `/mp6` file system.

**Seed.** `res/initial_pipeline_cache.db` ships with every build (next to
the exe on Windows, an APK asset on Android, the preloaded `res/` tree on the
web). It holds every scene's set, recorded by
`tools/generate_shader_seed.py`, which plays the boot, every board, minigame
and mode in hidden windows with scripted input. What a computer party reaches
only by chance is forced: every scene is recorded with three character sets
(`MP6_TEST_CHARS`), so all eleven playable characters are seen everywhere, and
boards run `MP6_TEST_CAPSULE_SWEEP`, where each computer turn uses the next
capsule, so every capsule effect (the Metal Mushroom's metal characters, the
creatures and objects capsules bring in) is recorded. The seed stores what the
runs reached (`aurora_meta` `coverage`), and `tests/test_shader_seed_coverage.py`
fails when a playable scene, character set or capsule is missing. Recording
runs at most 2 games at a time (`--jobs`), below normal priority, and
`--resume` continues an interrupted recording. The seed is read in place
(never copied into the local cache), so it costs nothing at startup and a new
build's seed applies at once.

**Prewarm.** When a scene starts loading, its set (this device's recording
plus the seed's, in first-use order) is queued. Native builds compile it on
background compile threads (2 on Android, 1-4 on desktop by core count,
below-normal priority) while the load screen runs. The web has no threads,
so the browser builds the set asynchronously (`createRenderPipelineAsync`) a
few per frame, only while the GPU is idle. Pipelines recorded at another
anti-aliasing setting are replayed at the current main sample count, so a
seed recorded with 4x MSAA serves FXAA or no-AA players too. The same goes
for motion vectors (a temporal upscaler or motion blur): main-target
pipelines are replayed without them, and also with them while presented
frames write them (hidden frames never do). The seed has none, so before
this a DLSS player's scenes prewarmed only pipelines his presented frames
never drew (w05, 2026-11-14: draws stalled 226 ms at the scene's first tick
and 87 ms later on, both building a motion vector pipeline whose
ubershader state nobody had recorded).

**Ubershader.** A draw whose specialized pipeline isn't built yet draws
through the GX ubershader instead (`lib/gx/ubershader.cpp`, base patch
0089): one WGSL module that interprets the draw's TEV stages, swap tables,
konst selects, indirect stages, alpha compare, fog, texgen, lighting and
vertex formats from data packed into its uniform block. It renders the same
pixels as the specialized pipeline (checked byte for byte, see below), and
the specialized pipeline replaces it once built. WebGPU has no texture
binding arrays, so it picks among the 8 texture slots with a switch, and it
needs one pipeline per fixed-function state (blend, depth, cull, polygon
offset, write masks, sample count, line mode, motion vectors). The states
are those of the recorded pipelines (with motion vector variants while
motion vectors are on), so a draw in a state nobody recorded has no stand-in
and builds its specialized pipeline on the spot: 1-3 ms from Dawn's cache,
20-230 ms if it was never compiled. Compiling one
state can cost considerably more than compiling a specialized pipeline.
The Windows player builds fallback states on first launch. Android and
web players skip the desktop fallback scan.
On those platforms the first-launch build already leaves
every recorded pipeline a few-ms cache hit, while the states' compiles halved
the S22+'s board tick rate for minutes, and a board drawn entirely through
the ubershader ran ~10x slower on its GPU (below).

**First-launch build.** The first launch on a GPU or driver, and the first
after the seed or the ubershader changes, builds every pipeline any recorded
scene uses. The boot set stays resident. Dawn or the browser caches compiled
shaders so later scenes can recreate their specialized pipelines. The key
includes the adapter, driver, seed, ubershader source, sample count and motion
vectors. The Windows player also includes per-pixel lighting and the material
attachment. An interrupted build resumes from the available driver cache.

On Windows the player applies the launch settings before selecting fallback
states. For every recorded main-target state it prepares the ordinary pass,
the material attachment when ray-traced lighting needs it, and the motion
variants when requested. Material tags share a fallback program. Water needs
its own varyings, so recorded water pipelines stay resident.

**Repeat launches on Windows.** Dawn keeps compiled binaries on disk.
Pipeline objects belong to a single device instance. When the profile
matches and Dawn still has a completed, nonempty cache, the player queues
boot clears and opening layouts first. A low-priority worker reads the GX
fallback catalog. Play can proceed without waiting for that queue. Each scene
prioritizes the shared layouts and specialized water it can use before it
queues the individual draws. The transition checks the first 30 frames
against those layouts. Other boards' water stays off the startup queue.

Play rechecks Picture settings. A new target layout, lost binary cache, or
changed profile takes the first-launch path. That work overlaps the launcher
and must finish before play, including when the launcher is skipped. A missing
local database, a threadless backend, or SQLite without serialized access
keeps the synchronous fallback. Before the first tick the player creates the
enabled ray-tracing depth and composite passes with the renderer's formats.
A state absent from both the seed and local recordings can still compile at
first use. The optional FPS counter is independent of shader preparation.

Android starts compiler threads while the player chooses files, imports
content and changes settings. After Play, the progress screen appears only
for any remaining work. Skipping the menu still waits for completion before
the game starts. Closing the launcher cancels startup. A warm cache bypasses
both the compiler queue and progress screen. The web build prepares shaders
before the launcher because it has no native compilation threads.

Developer builds accept `MP6_SHADER_WARMUP=1` to wait before the launcher,
`MP6_SHADER_WARMUP=async` to continue into gameplay on desktop and Android,
or `MP6_SHADER_WARMUP=0` to skip compilation. A crash during preparation
counts as a prewarm crash (see Safety).

**Next scene ahead.** The game knows the scene it starts next seconds
before it links it: the party setup commits the chosen board and then plays
its departure and a 60-frame wipe (`mp6_scene_next` in the mdparty patch),
and the instructions screen names its minigame when it starts
(`mp6_event_prefetch_next`). That scene's set is queued then
(`aurora_prewarm_pipeline_scene`), at the front of the background queue, so
one compile thread builds it while the current scene plays and the next
scene's first frames find their pipelines resident. A scene in between (the
instructions screen) keeps it building; the announced scene's own scene
change takes over whatever is still queued. PC with phone settings (no
ubershader states, two compile threads), w01 from the party setup: 775
pipelines built during the departure (622 ms of one thread), the board linked
with 0 queued and its first-frames hold went from 42-86 ms to 0 (the board's
first tick 47.8 -> 16.8 ms).
`MP6_PIPELINE_PREWARM_NEXT=0` turns it off. Threadless backends (the web)
don't take it.

**Black-screen hold.** On the web a module swap's black screen stays up
until the new scene's recorded set (first-use order, up to 300) is built, at
most 3 s, logged as `Pipeline scene first frames: N/M ready after X ms`. The
web has no compile threads to build the set during the load, so without the
hold its first frames would build most of it in view. Desktop and Android
hold only for the pipelines the scene draws in its first 30 frames that no
built ubershader state can stand in for (all of them on Android, which
builds no states), at most 1.5 s: the game links a scene and draws it on the
next tick, so the load gives the compile threads no time.
`MP6_PIPELINE_SCENE_HOLD_MS` sets the cap anywhere (0 turns it off).
While it holds, the held thread builds the set's entries no compile thread
has started yet instead of only waiting (the compile threads run at low
priority, on phones two of them; `MP6_PIPELINE_HOLD_HELP=0` only waits).
The scene change itself runs on the game thread (`Pipeline scene 0x..: ...
(X ms, Y reading the set)`): a board's is ~4-5 ms on PC, two thirds of it
reading the set from SQLite with a zlib inflate per config.

**No skipped draws.** A draw whose pipeline isn't built never goes missing:
it draws through the ubershader (desktop, once its state is built) or builds
its pipeline on the spot, on every platform. The web used to skip such draws
while the browser built the pipeline asynchronously, which left new objects
and particle effects out of their first frames, so they popped in partway
through their animation (iPhone, 2026-10-21: 365-2200 skipped draws per 5 s
window, most at scene starts). After the first-launch build the browser's
shader cache already holds the pipeline. `?asyncshaders` restores skipping
for comparison; `skipped=` in the `[MP6-PIPE]` line counts them.

**Memory.** On Android and the web, a scene change releases pipelines the
new scene doesn't use and that nothing drew in the last 120 frames, and drops
prewarm still queued for the previous scene. The web prewarms at most 300 of
a scene's pipelines (Safari's GPU process died at ~500-950 live pipelines).
Desktop keeps everything.

**Safety.**
- Configs carry a version and are size-checked, so stale rows are skipped.
- A sentinel file exists while prewarm builds are outstanding. If the app dies
  during prewarm, the next launch clears this device's recording (the seed
  still applies). If it happens again, prewarm stays off until the bundled
  seed changes.
- Dawn's blob cache is cleared when the GPU adapter or driver changes (its
  entries can never be read again) or when it outgrows its budget
  (256 MB mobile, 1 GB desktop, `MP6_DAWN_CACHE_BUDGET_MB`). The budget is
  never below twice what the last complete first-launch build left
  (`full_build_bytes` in the cache's own meta table), and a launch that
  clears the cache runs the first-launch build again: before, a cleared
  cache kept the "built" mark, and every scene then compiled its shaders
  from scratch in play until the next GPU, driver or seed change.
- Graphics caches live in `gpu-cache-v3/`, away from saves and settings.

**Offline.** The seed ships inside the preloaded `res/` bundle, which the
service worker precaches with the engine, so an installed PWA loads it with
no connection (verified in Chrome on the S22+ with the server stopped). The
boot log says `[MP6-PIPE] seed ok: <id>` or `seed MISSING: <why>`; the page
reports a missing seed as an error, and reports made offline are kept in
localStorage and delivered after the next one that gets through.

## Telemetry

With `MP6_TICK_RATE_LOG=1`, every 5-second window logs a line beside
`[MP6-TICKRATE]` (stderr; logcat tag `mp6` on Android):

    [MP6-PIPE] window=5.00s stalls=0 stall_ms=0.0 stall_max_ms=0.0 built=90 build_ms=63.5 prewarmed=90 queued=0 resident=129 tick=3254 uber_draws=0 skipped=0

- `stalls`, `stall_ms`, `stall_max_ms`: draws that waited for a pipeline (mid-frame compiles).
- `built`, `build_ms`: every pipeline created, on any thread.
- `prewarmed`: how many of those were built ahead of use.
- `uber_draws`: draws that went through the ubershader.
- `skipped`: draws left out because their pipeline wasn't built (only with `?asyncshaders`).

The first-launch build logs `[MP6-PIPE] first-launch build: N pipelines in X ms`
behind the screen, and Aurora's `First-launch pipeline build: N pipelines in
X ms in the background` when it finishes beside play.

Aurora also logs one line per scene:
`Pipeline scene 0x7b: 91 recorded, 91 usable, 87 queued to build, ...`.

Levers:
- `MP6_PIPELINE_THREADS=N` sets the number of compile threads; 0 builds between frames.
- `MP6_GPU_CACHE_PATH=<dir>` uses a separate cache folder, for cold-cache tests.
- In developer builds, `MP6_GX_UBER=0|1|2` selects specialized shaders only,
  the usual fallback or the ubershader for every eligible GX draw.
- In developer builds, `MP6_GX_UBER_STATES=N` sets how many states to build.
- `MP6_PIPELINE_WARMUP_THREADS=N`: threads for the first-launch build.
- `MP6_PIPELINE_WARMUP_GAME_THREADS=N`: compile threads a background first-launch build may use at once while a game scene runs (default 2).

## Ubershader check

With `MP6_UBER_VERIFY=1` Aurora alternates whole presents between the
specialized pipelines and the ubershader. With the Unlocked FPS replay on and
its interpolation off, consecutive presents of one tick draw the same
recorded GX command stream, so each such pair is the same recorded configs
drawn both ways, and the two must be byte-identical. (Two separate
runs can't be compared: async loads make the game's frames differ.) Result
2026-10-20: 67 of 67 pairs identical across the three scenes, with 1-1.6
million ubershader draws per 5 s.

## Regenerating the seed

    python tools/build.py --configuration release
    python tools/generate_shader_seed.py --fresh            # all modules, ~25 min, 5 at a time
    python tools/generate_shader_seed.py --scenes w02dll    # re-record some, then merge again
    python tools/generate_shader_seed.py --update --fresh --scenes m611dll m677dll   # add to the current seed

`--scenes` alone merges only the recordings under `build/shader-seed/cache`,
so without the full recording there it would ship a seed of those scenes
only. `--update` keeps the current seed's scene entries and coverage and adds
the new recordings to them: the way to fill in scenes whose sets are missing
or nearly empty (`python tools/shader_seed_gaps.py <cache.db>` shows them).

An additive GX update can preserve completed Windows builds. The generator
checks that every previous configuration and scene assignment survives and
that only GX entries were added. In that case it records the compatible
`warmup_base` alongside the new `seed_id`. The player uses that base only
for the desktop warmup key. The actual seed ID still identifies the content
and controls crash recovery. Replacing configurations or adding another
pipeline type requires a new full build.

Re-record when shader generation changes (the seed's configs stay valid
otherwise) and before a release. Forced board loads set up a computer-only
party (`mp6_dll_bridge_selftest_board` in `dll_bridge.c`), so boards play on
their own.

## Harvesting real play

Scripted runs reach far less than people playing: three of the owner's
sessions (2026-11-13/14, boards w02 and w05) drew 4230 pipelines the seed
didn't list for their scene, 1118 on w02 alone, counting pipelines that differ
only in anti-aliasing, per-pixel lighting or motion vectors as one (Aurora
replays those at the player's settings). Every player's runtime cache
(`pipeline_cache.db` in the game's `gpu-cache-v3` folder; on Windows under
`%APPDATA%\mp6native [mp6-native]\`) holds exactly what their scenes drew, so
it can go into the seed:

    python tools/shader_seed_gaps.py <pipeline_cache.db>              # what the seed misses, per scene
    python tools/generate_shader_seed.py --harvest <pipeline_cache.db>

`--harvest` copies the cache (with its write-ahead log; the original is never
changed) to `build/shader-seed/harvest/`, and every later merge, including
`--fresh` recordings, includes the harvested copies. The merge keeps one entry
per pipeline that differs only in those settings, takes configs from the seeds
the recordings ran with as well, leaves out configs from older builds, and
prints how many scene entries had no usable config. Harvesting the three
sessions above took the seed from 2814 to 4850 pipelines (8607 to 12837 scene
entries, 1.09 to 1.76 MB), so the first-launch build has ~70% more to build.

`shader_seed_gaps.py` also reads captures (`MP6_PERF`), listing the draws that
waited for a pipeline per scene, and `--max-missing N` makes it fail when a
cache needs more than N pipelines the seed lacks: run it on a cache from a
fresh play session before a release.
