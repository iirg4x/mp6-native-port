/* The game-event bus. Boot mixes frame-counted and wall-clock waits, so the
 * tick at which a screen accepts input moves with machine speed and a
 * tick-scheduled press can land on the wrong screen. Instead the game's state
 * is posted here as events that input scripts (src/os/input_script.c) can wait
 * on.
 *
 * Each post prints one line:
 *     [EVENT] <key>=<value> num=<n> tick=<t> seq=<s>
 *   key    dotted lowercase ("ovl.start", "dll.bound")
 *   value  short string ("w01dll"), "-" when numeric only
 *   num    numeric form (overlay id, SE id), 0 when not meaningful
 *   tick   mp6_tick_count when posted
 *   seq    global 1-based counter, so a waiter can ask for events after it
 *          started
 *
 * Posts happen only at state changes: a scan of at most MP6_EVENT_SLOT_MAX
 * keys and a printf, no allocation or locking. Most events come for free:
 * OSReport hands each line to mp6_event_scan_line(), which recognises the
 * game's own overlay and DLL messages. The rest are posted by port code (the
 * SE mixer, the board runtime). */
#ifndef MP6_EVENTS_H
#define MP6_EVENTS_H

#include "mp6_build.h"

#ifdef __cplusplus
extern "C" {
#endif

#if MP6_INPUT_SCRIPTS
#define MP6_EVENT_SLOT_MAX 32 /* distinct keys tracked; posts beyond this still print */
#define MP6_EVENT_KEY_MAX 24
#define MP6_EVENT_VAL_MAX 40

/* Publish one event. `sval` may be NULL (prints "-"). Always prints; also
 * records the key's latest value and bumps the global sequence counter. */
void mp6_event_post(const char *key, long nval, const char *sval);

/* The global sequence counter (number of events posted so far). A waiter
 * samples this when it starts waiting, then asks whether its key has fired
 * with a strictly greater seq. */
unsigned long mp6_event_seq(void);

/* The seq at which `key` last fired, or 0 if it never has. */
unsigned long mp6_event_last_seq(const char *key);

/* Nonzero when `key` has fired at least once AND (want == NULL, or `want`
 * equals either the recorded string value or the decimal spelling of the
 * recorded numeric value). This dual match is deliberate: a caller may
 * write either `ovl.start/w01dll` or `ovl.start/123` and mean the same
 * thing, without needing to know which form the producer chose. */
int mp6_event_matches(const char *key, const char *want);

/* Recognise the game's OWN OSReport wording and republish it as typed
 * events (see the header comment). Safe to call with any text; unknown
 * lines are ignored. Cheap: a handful of anchored prefix compares. */
void mp6_event_scan_line(const char *line);
#else
#define mp6_event_post(key, nval, sval) ((void)0)
#define mp6_event_matches(key, want) 0
#endif

/* Overlay number -> the decomp's own overlay name (from include/
 * ovl_table.h, the same table game/ovllist.c builds its filename list
 * from), or NULL when out of range. */
const char *mp6_event_ovl_name(long ovlNo);

/* The player sends overlay IDs directly. Scene prefetch never depends on log text. */
void mp6_scene_requested(long ovlNo);
void mp6_scene_started(long ovlNo);

/* The game has decided the overlay it starts next, seconds before it links
 * it (the party setup's chosen board during its departure; the minigame an
 * instructions screen introduces). The renderer builds that scene's recorded
 * shaders now, in the background, so its first frames find them ready
 * (aurora_prewarm_pipeline_scene). */
void mp6_scene_next(long ovlNo);

#ifdef __cplusplus
}
#endif

#endif /* MP6_EVENTS_H */
