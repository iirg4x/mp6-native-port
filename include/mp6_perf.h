#ifndef MP6_PERF_H
#define MP6_PERF_H

/* Performance capture (src/diag/perf_capture.c, docs/DEBUGGING.md).
 *
 * MP6_PERF=<file>, or the console's `perf start [file]` / `perf stop`, writes
 * one text line per tick, per frame, per scene change and per hitch;
 * tools/perf.py reports on a capture and compares two. Off, each hook costs
 * one load.
 *
 *   MP6_PERF=<folder>/        a new file named by the time, in that folder
 *   MP6_PERF_SCENE=<overlay>  capture only that scene (e.g. m648dll, w01dll),
 *                             from the tick it starts, and end the run when
 *                             it ends
 *   MP6_PERF_TICKS=<n>        end the run n ticks after the capture started
 *   MP6_PERF_SAMPLE=1|2       Windows, Android: also sample the game thread (2: and
 *                             the render worker and frame thread) and name the
 *                             hottest functions per scene and inside every hitch.
 *                             0 turns off the diagnostic's default (below)
 *   MP6_PERF_STACKS=<file>     with MP6_PERF_SAMPLE, save a speedscope JSON file
 *                             at capture stop (sample counts by thread)
 *   MP6_PERF_GPU=0            leave GPU pass timestamps off
 *   MP6_PERF_GPU_PASSES=1      keep individual WebGPU pass intervals
 *   MP6_PERF_CLOCK_ROOT=<dir>  read the clock files (P below) under <dir>
 *                             instead of / (any platform; a test lever)
 *
 * Records (times in ns; t counts from the start of the capture):
 *   I key=value ...           what was measured: window, tick rate, settings,
 *                             frame_budget_ns (the time one frame may take:
 *                             the display's refresh period with Unlocked FPS
 *                             on, a tick otherwise)
 *   S tick t name             a scene (overlay) started
 *   L previous restored t     a savestate replaced the game tick counter
 *   B tick t frame_ns tick_ns presentation and simulation budgets from time t
 *   T tick t game endframe overlay seal vipost late slack procs draws self
 *                             one tick: the game's own slice, handing the
 *                             frame to the renderer (overlay is the part of
 *                             that spent on the launcher overlay), sealing it
 *                             for Unlocked FPS, post-retrace work, how late
 *                             the tick woke, the idle time it had left, the
 *                             part of game spent inside processes, draw
 *                             calls, and the capture's own cost inside game
 *   F t seq replay content tick
 *                             a frame handed to the renderer (replay = 1 for
 *                             an interpolated one); content is the moment of
 *                             game time it shows, in thousandths of a tick
 *                             (-1 with Unlocked FPS off)
 *   D seq t                   host time just after a successful surface present
 *   W seq start end           render-worker elapsed host time, including waits
 *   N seq draws               encoded WebGPU draw commands (-1 unavailable);
 *                             a later held present may add to the same seq
 *   U seq span between name=ns|...
 *                             first-to-last WebGPU timestamps and named pass
 *                             totals. Durations have no shared CPU time origin.
 *   V seq first_gpu_ns count name=offset_ns,duration_ns|...
 *                             individual WebGPU pass intervals in encode order.
 *                             Offsets are relative to the first timestamp in
 *                             this submission on the independent WebGPU clock.
 *   R seq accel dispatch measured expected
 *                             native DXR GPU durations across this frame's
 *                             camera jobs, valid when measured == expected
 *   K id tick from to kind    a hitch: kind `frame` is a gap between two
 *                             frames on screen of over one and a half frame
 *                             budgets, `tick` a tick whose work took over its
 *                             simulation budget; from and to are its span
 *   H id thread count total name
 *                             a sampled function inside hitch id (thread g =
 *                             game, r = render worker)
 *   X tick ns addr            a process that took a large part of a slow tick
 *   C tick stalls stallms maxms built
 *                             draws that waited for their pipeline (shader)
 *                             to be built during this tick, and how long
 *   E addr calls sum max      a process over the scene that just ended (max
 *                             is its worst tick)
 *   G tick frames span spanmax between name=ms|...
 *                             rolling GPU averages in older captures
 *   Q scene thread count total name
 *                             a sampled function over scene number `scene`
 *   A addr name               the name of a process entry address
 *   P t key=value ...         Android: clocks once a second (gpu_mhz, gpu_busy %,
 *                             gpu_max_mhz, cpu<policy>=MHz); I clock_gpu= and
 *                             clock_cpu= say once which files could be read
 *
 * H, Q and A lines need symbol names, which are slow and lock-taking to look
 * up: a resolver thread makes them and the recording thread copies them into
 * the file later, so they may follow other records (they are keyed by hitch
 * id, scene number and address). I resolver_* at the end says what that cost. */

#include <stdint.h>
#include "mp6_build.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Leave no calls, argument evaluation, files, timers, or sampling threads. */
#define mp6_perf_on 0
#define mp6_perf_stop() ((void)0)
#define mp6_perf_line(...) ((void)0)
#define mp6_perf_tick(tick) ((void)0)
#define mp6_perf_proc_slice(entry, ns) ((void)0)
#define mp6_perf_scene(name) ((void)0)
#define mp6_perf_restore(tick, scene) ((void)0)

#ifdef __cplusplus
}
#endif

#endif
