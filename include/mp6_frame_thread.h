#ifndef MP6_FRAME_THREAD_H
#define MP6_FRAME_THREAD_H

/* Facts the tick's draw code needs about its own output, read from the GX
 * stream it has recorded (src/gx/frame_interp.c) instead of asked of the
 * renderer. With them the game thread does not have to wait for the decoder,
 * which is what lets frames be built on another thread. */

#include <stdint.h>
#include "mp6_build.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int zCompare, zFunc, zUpdate; /* GXSetZMode as last recorded */
    int colorUpdate, alphaUpdate; /* GXSetColorUpdate / GXSetAlphaUpdate */
    int offscreen;                /* drawing goes to something other than the EFB */
} Mp6FiScanState;

/* 0 when no stream is being captured or it could not be read. */
int mp6_fi_scan_state(Mp6FiScanState *state);
int mp6_fi_scan_depth_serial(uint64_t *serial, uint32_t *frame);

/* MP6_FT_VERIFY=1: every answer taken from the stream is also asked of the
 * renderer the old way, and the two are compared. `what` names the question. */
enum {
    MP6_FT_COPY_CLEAR,
    MP6_FT_SINGLE_DRAW,
    MP6_FT_WRITE_MASKS,
    MP6_FT_COVER_SIZE,
    MP6_FT_CHECKS
};
static inline int mp6_ft_verify(void) { return 0; }
#define mp6_ft_check(what, agree) ((void)0)

/* Deferred tick (MP6_FT_DEFER=1): while the tick draws, the port's hooks
 * only record a marker (mp6_ft_noting() is 1 and they must not touch the
 * renderer); mp6_ft_tick_decode() then builds the tick's frame from the
 * recorded GX bytes, running each hook where its marker stands. */
int mp6_ft_noting(void);
int mp6_ft_defer_supported(int threaded); /* decode on the frame thread (1) or game thread (0) */
/* A hidden Android MSAA scene may start recording after the first
 * camera has drained its native shadow maps on the game thread. */
void mp6_ft_defer_hidden_scene(uint64_t serial);
void mp6_ft_tick_decode(void);
void mp6_fi_note_ao_reset(int camera);
void mp6_ao_camera_reset_recorded(int camera);
void mp6_scene_post_begin_decode(void);
int mp6_rt_batch_enabled(void);

/* Frame thread (MP6_FT_THREAD=1, src/gx/frame_interp.c). Called by the tick
 * boundary (VIWaitForRetrace) on the game thread:
 *   mp6_ft_recorded()   the tick now ending was recorded for the frame thread
 *   mp6_ft_park()       stop it after the frame it is building
 *   mp6_ft_seal()       take the tick's GX bytes into its stream (parked)
 *   mp6_ft_begin_tick() arm the next tick for it, if this one can be; 0 = the
 *                       game thread decodes the next tick itself
 *   mp6_ft_resume(sync) let it run again; sync = it first decodes the sealed
 *                       tick's frame and builds one frame of the new pair,
 *                       and this call waits for that
 *   mp6_ft_drain_presents() account the frames it presented */
int mp6_ft_recorded(void);
/* Called before mp6_ft_park() at the end of a tick recorded for the frame
 * thread, with the time the tick's game slice began: waits until the tick's
 * fixed hand-over point on the tick clock (see frame_interp.c). */
void mp6_ft_seal_wait(long long tickStartNs);
/* The hand-over that mp6_ft_seal_wait opened is over (the frame thread is at
 * work again, or parked for a tick of the game thread's). */
void mp6_ft_handover_done(void);
/* Whether the next tick would be handed to the frame thread (no side effect). */
int mp6_ft_would_arm(void);
/* The session's choice: frames built on the frame thread, or by the game
 * thread as in builds without it. Not saved. */
int mp6_ft_wanted(void);
/* The tick being played is one the frame thread builds the frames of. */
int mp6_ft_active(void);
void mp6_ft_set_wanted(int on);
void mp6_ft_park(void);
void mp6_ft_seal(void);
int mp6_ft_begin_tick(void);
void mp6_ft_resume(int sync);
int mp6_rt_material_target_recorded(void);
void mp6_rt_use_material_target(int enabled);
void mp6_rt_end_tick(void);
void mp6_rt_end_frame_decode(void);
int mp6_ft_on_frame_thread(void);

/* The two halves of a frame's begin hooks (see mp6_ao_begin_frame). */
void mp6_ao_begin_tick(void);
void mp6_ao_begin_frame_decode(void);
void mp6_rt_begin_tick(void);
void mp6_rt_begin_frame_decode(void);
void mp6_scene_post_begin_tick(void);
void mp6_scene_post_begin_frame_decode(void);

#ifdef __cplusplus
}
#endif

#endif
