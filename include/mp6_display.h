/* The display holding the game window, live present sync, and launch
 * output choice. Pacing uses the current output's exact rate. Only the
 * developer build needs names and comparisons with other outputs. */
#ifndef MP6_DISPLAY_H
#define MP6_DISPLAY_H

#include "mp6_build.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The layout is shared. The player leaves the diagnostic fields (name,
 * isHighestRefresh and the present-mode label) zero-initialized. */
typedef struct {
    int  valid;            /* 0 before the window exists */
    char name[64];
    int  w, h;             /* current mode, in its own pixels */
    int  refreshHz;
    int  refreshMilliHz;   /* exact rate * 1000 */
    int  isHighestRefresh; /* 0 = another output refreshes faster */
    int  vsyncOn;          /* live state, not the config */
    char presentMode[24];
    int  presentModeExact; /* 1 = Aurora's logged mode; 0 = requested class */
    int  uncapped;         /* dev builds on Android, VSync Off: frames not held to the refresh */
} Mp6DisplayInfo;

/* Return 1 with the current mode, 0 when the window or display is unavailable. */
int mp6_display_info_get(Mp6DisplayInfo *out);

/* Seeded from Aurora's init value; changed only by mp6_display_set_vsync. */
int mp6_display_vsync_enabled(void);
/* A frame can reach the screen mid-refresh (no compositor, vsync off), or
 * frames are wanted past the refresh rate anyway (dev builds on Android with
 * VSync Off): either way the frame thread does not pace to the refresh. */
int mp6_display_can_tear(void);

/* Once per frame in loops with no other pacing (the pre-boot menu): with
 * present sync off, sleep out the rest of the refresh period. */
void mp6_display_pace_frame(void);

/* Change present sync for this session (no-op when unchanged). Applied when
 * Aurora dequeues its refresh event, which is always between frames. Web:
 * always on. Android: always MAILBOX; in dev builds Off makes it uncapped. */
void mp6_display_set_vsync(int on);

/* Game-thread changes; output movement and AA are applied between frames. */
int mp6_display_select(const char *name);
void mp6_tick_rate_refresh(void);
void mp6_launcher_apply_pending_settings(void);


/* Seed the live vsync state and the crossing latch, and register `vsync`. Call
 * after the window exists with the config.vsync given to Aurora. Without the
 * latch seed the first real crossing is swallowed (SDL sends no display event
 * at window creation). */
void mp6_display_init(int vsyncOn);

/* Move the window to the resolved launch position. Aurora treats any negative
 * coordinate as "undefined", so outputs left of the primary needed this.
 * Also runs the crossing follow. */
void mp6_display_apply_launch_pos(void);

/* Second half of a cross-output reconfigure, once per event drain after
 * aurora_update(). A same-mode Configure doesn't re-associate the swapchain
 * with the new output, so the present mode is flipped away and back across
 * two drains (Aurora defers each Configure to an event). */
void mp6_display_pump_pending_reconfigure(void);


/* Resolve the launch position before aurora_initialize: 1 with absolute
 * desktop coordinates, 0 to keep SDL's default. Automation keeps the default
 * unless MP6_WINDOW_DISPLAY is set. reqW/reqH follow Aurora's own defaults
 * (0 -> 1280x960, at least 640x480). Absolute coordinates because SDL display
 * IDs don't survive the SDL video quit done here. */
int mp6_display_resolve_launch_pos(int launcherMode, unsigned int reqW,
                                   unsigned int reqH, int *outX, int *outY);

#ifdef __cplusplus
}
#endif

#endif /* MP6_DISPLAY_H */
