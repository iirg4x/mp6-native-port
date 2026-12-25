/* In-game developer console. Hot files see only the single extern calls
 * declared here.
 *   console_core.c   commands, output ring, levers, tokenizer, history (plain
 *                    C, links headless, so tests drive it without a window)
 *   console_stats.c  the sampler and every panel's text (both builds)
 *   ui/console.cpp   the RmlUi input bar and log page (windowed only)
 *   ui/overlay.cpp   the stat overlays, in the always-on passive document
 *
 * The console starts unavailable and only the launcher's first in-game frame
 * makes it available, so automation runs can never open it, show an overlay
 * or have a key captured. */
#ifndef MP6_CONSOLE_H
#define MP6_CONSOLE_H
#include "mp6_build.h"

#ifdef __cplusplus
extern "C" {
#endif

/* No console object, cvar storage, or hot-path counters in a player.
 * Arguments to a disabled probe must not be evaluated. */
static inline int mp6_console_is_open(void) { return 0; }
static inline int mp6_console_captures_input(void) { return 0; }
#define mp6_console_stats_active 0
#define mp6_console_note_proc_slice(entry, ns) ((void)0)
#define mp6_console_savestate_reset() ((void)0)
#define mp6_console_cvar_get(id, value) 0

#ifdef __cplusplus
}
#endif

#endif /* MP6_CONSOLE_H */
