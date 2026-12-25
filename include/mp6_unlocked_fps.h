/* Unlocked FPS: simulation stays at 60 Hz, and the frames between ticks replay
 * the last tick's retained Aurora GX stream with position matrices advanced.
 * No game callback runs during a replay, so game state advances once per tick.
 *
 * Pairing: a matrix is named (camera, model slot, creation generation, sub,
 * ordinal), never by stream position. `sub` is 0xFFFF inside the model
 * bracket, the push-order rank for objects Hu3DDrawPost emits later in depth
 * order (two thirds of a board's matrices), 0x4000 + object index for HSF mesh
 * loads and 0x8000 + index for their AO copies. Layer hooks get a pseudo-slot
 * above HU3D_MODEL_MAX. Every matrix in a 3D camera must carry a key
 * (MP6_FI_DIAG>=3's `incam` counter is zero): a camera pan moves every
 * modelview, so one left at the tick pose tears for a frame.
 *
 * Every rejection (no key, membership change, duplicate, camera cut, failed
 * gate) emits the tick's own bytes, so a replay can never drop a draw.
 *
 * Rewrite: O(alpha) = compose(advance(decompose(A), decompose(B), alpha))
 * + (B - compose(decompose(B))). The residual carries shear that TRS loses,
 * so O(0) == B exactly. Replays extrapolate (t = 1 + alpha) unless Smooth mode
 * is on, so each channel is gated: translation >= 50 units or rotation over
 * ~10 degrees snaps the pair; a scale ratio over FI_SCALE_SNAP_RATIO holds the
 * whole scale (the dice squash) while translation and rotation advance. The
 * view matrix is rigid, so the scale gate is camera-independent.
 *
 * Replay admission uses Aurora's non-blocking try-begin and try-acquire calls,
 * so a replay never waits on resources inside the simulation deadline.
 * Without AO hooks, later replays of a tick reuse the first one's recorded
 * draws with only matrix uniforms patched (aurora_gx_replay_stream).
 *
 * MP6_UNLOCKED_FPS=0|1 overrides the setting. Diagnosis levers:
 * MP6_FI_NO_INTERP, _NO_RESIDUAL, _NO_SCALE_HOLD, _SCALE_SNAP=<r>,
 * _RETAINED=0, _RETAINED_VERIFY=1; MP6_FI_DIAG>=1 prints the reuse census and
 * >=3 the per-replay pairing and rewrite census. */
#ifndef MP6_UNLOCKED_FPS_H
#define MP6_UNLOCKED_FPS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int mp6_unlocked_fps_enabled(void);

/* How long the tick frame waited to open; replays leave that much of the
 * window free so the queue drains before the deadline. */
void mp6_fi_note_begin_wait(int64_t waitNs);

/* This tick's game slice (previous retrace return to this retrace's entry). */
void mp6_fi_note_tick_times(int64_t gameStartNs, int64_t gameEndNs);

/* Smooth mode chooses between showing the native tick and rendering the
 * known interval between the last two ticks. */
int mp6_fi_smooth_hide_tick(void);

/* The resolved scheduler policy: free-run has no replay window, so nothing is
 * retained. */
int mp6_tick_interpolation_possible(void);

/* View-space replay guard for rigid geometry up to localRadius from
 * its matrix origin. INFINITY means retain its normal draws. */
float mp6_fi_rigid_cull_padding(const float matrix[3][4], float localRadius);

void mp6_fi_note_frame_begin(void);
void mp6_fi_note_frame_end(void);

/* GXLoadPosMtxImm hook: records identity only while a capture is armed. */
void mp6_fi_stream_note_pos_mtx(void);

/* One replay before the absolute deadline: 1 = presented, 0 = continue the
 * normal wait, -1 = transient queue pressure (yield and retry against the same
 * deadline). */
int mp6_fi_idle_present(int64_t deadline_ns, int64_t period_ns);

/* A successful last intermediate can commit its exact endpoint. The
 * throttle keeps offering that endpoint through its normal spin tail. */
enum { MP6_FI_ENDPOINT_PENDING = 2 };
int mp6_fi_window_present(int64_t deadline_ns, int64_t period_ns);

/* Before each tick frame opens, given mp6_fi_smooth_hide_tick() and Quick
 * Party's hide decision: 1 = hide it (aurora_hide_next_frame). A Smooth tick on
 * the refresh grid is instead rendered in full and held
 * (aurora_hold_next_frame), to be shown in its tick's last slot rather than
 * drawn again as a replay. */
int mp6_fi_tick_frame_hidden(int smooth_hide, int quick_hide);

/* The moment of game time the frame just presented shows, in thousandths of
 * a tick; -1 while Unlocked FPS is off. */
long long mp6_fi_shown_content_milli(int replay);

void mp6_present_counters_add(long begins, long ends);

/* Drop retained history across a savestate load. */
void mp6_fi_savestate_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* MP6_UNLOCKED_FPS_H */
