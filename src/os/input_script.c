/* The deterministic --input-script engine. It needs only the tick counter and
 * the event bus (include/mp6_events.h), so it lives in both builds: the
 * windowed build ORs its buttons in from mp6_pump_keyboard_to_pad(), headless
 * from shims_manual.c's VIWaitForRetrace, one advance per tick before
 * PadReadVSync samples PADRead. Before the move, headless silently ignored
 * --input-script, so every board-reaching route needed a window. Inert without
 * an --input-script, so unscripted logs are unchanged. */
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <dolphin/pad.h>

#include "mp6_boot.h"    /* mp6_tick_count + the three entry points' decls */
#include "mp6_events.h"  /* the game-event bus waitev/pressuntil block on */
#include "mp6_parse.h"   /* strict operational script numbers */

/* ---------------------------------------------------------------------
 * Input script: PAD state injected through PADSetVirtualStatus on the
 * internal tick counter, so scripted runs don't depend on window focus or OS
 * input injection.
 *
 * Steps, separated by ';', e.g. "wait:180;press:start;wait:60;press:a":
 *   wait:N     advance N ticks.
 *   press:X    hold X (start/a/b/x/y/z/l/r/up/down/left/right) for one tick.
 *              Presses with no wait between them land on the same tick.
 *   stick:X    tilt the analog stick (up/down/left/right, +-72) for one tick;
 *              some menus (file-select name entry) only read the stick.
 *
 * Ticks are a poor unit here: boot screens mix frame counts with wall-clock
 * waits, so readiness moves with machine speed. These steps bind to game
 * events instead ('/' separates sub-arguments):
 *   waitev:<key>          wait for <key> to fire after this step starts.
 *   waitev:<key>/<value>  wait until <key>'s value is <value> (string or
 *                         number; satisfied at once if it already is).
 *   pressuntil:<btn>/<key>[/<value>]
 *                         press <btn> every `period` ticks until that holds.
 *   period:<N>            repeat interval for pressuntil (default 60).
 *   timeout:<N>           tick cap for waitev/pressuntil (default 5400); on
 *                         expiry it prints "[EVENT] script.timeout=<key>" and
 *                         continues, so a stalled route still ends and names
 *                         what it was waiting for.
 * e.g. "waitev:selmenu.ready;stick:right;...;pressuntil:a/ovl.start/w01dll"
 * --------------------------------------------------------------------- */
typedef enum {
    MP6_SCRIPT_WAIT,
    MP6_SCRIPT_PRESS,
    MP6_SCRIPT_STICK,
    MP6_SCRIPT_WAITEV,
    MP6_SCRIPT_PRESSUNTIL,
    MP6_SCRIPT_SET_PERIOD,
    MP6_SCRIPT_SET_TIMEOUT
} MP6ScriptStepType;

#define MP6_SCRIPT_EVKEY_MAX 24
#define MP6_SCRIPT_EVVAL_MAX 40

typedef struct {
    MP6ScriptStepType type;
    u32 waitFrames; /* MP6_SCRIPT_WAIT / SET_PERIOD / SET_TIMEOUT */
    u16 button;     /* MP6_SCRIPT_PRESS / MP6_SCRIPT_PRESSUNTIL */
    s8 stickX;      /* MP6_SCRIPT_STICK */
    s8 stickY;      /* MP6_SCRIPT_STICK */
    char evKey[MP6_SCRIPT_EVKEY_MAX]; /* WAITEV / PRESSUNTIL */
    char evVal[MP6_SCRIPT_EVVAL_MAX]; /* "" == any-fire (edge) form */
} MP6ScriptStep;

#define MP6_SCRIPT_MAX_STEPS 256
static MP6ScriptStep g_script[MP6_SCRIPT_MAX_STEPS];
static int g_scriptStepCount = 0;
static int g_scriptCursor = 0;
static u32 g_scriptWaitRemaining = 0;
static bool g_scriptActive = false;

/* Event-bound step state (see the spec comment above). g_scriptEvBaseSeq is
 * the global event sequence sampled when the CURRENT waitev/pressuntil step
 * was entered -- that is what makes the bare "waitev:<key>" form an EDGE
 * ("fires from now on") rather than a level ("has ever fired"), so a route
 * may wait on the same key repeatedly. g_scriptEvElapsed is the per-step
 * tick counter both the timeout and the pressuntil repeat period run off. */
static bool g_scriptEvEntered = false;
static unsigned long g_scriptEvBaseSeq = 0;
static u32 g_scriptEvElapsed = 0;
static u32 g_scriptEvPeriod = 60;    /* period:N default -- ~1s between repeats */
static u32 g_scriptEvTimeout = 5400; /* timeout:N default -- ~90s cap per wait */

static u16 mp6_script_button_from_name(const char *name, size_t len)
{
    if (len == 5 && strncmp(name, "start", 5) == 0) return PAD_BUTTON_START;
    if (len == 1 && name[0] == 'a') return PAD_BUTTON_A;
    if (len == 1 && name[0] == 'b') return PAD_BUTTON_B;
    if (len == 1 && name[0] == 'x') return PAD_BUTTON_X;
    if (len == 1 && name[0] == 'y') return PAD_BUTTON_Y;
    if (len == 1 && name[0] == 'z') return PAD_TRIGGER_Z;
    if (len == 1 && name[0] == 'l') return PAD_TRIGGER_L;
    if (len == 1 && name[0] == 'r') return PAD_TRIGGER_R;
    if (len == 2 && strncmp(name, "up", 2) == 0) return PAD_BUTTON_UP;
    if (len == 4 && strncmp(name, "down", 4) == 0) return PAD_BUTTON_DOWN;
    if (len == 4 && strncmp(name, "left", 4) == 0) return PAD_BUTTON_LEFT;
    if (len == 5 && strncmp(name, "right", 5) == 0) return PAD_BUTTON_RIGHT;
    printf("[TEST] input-script: unrecognized button name (len=%zu)\n", len);
    fflush(stdout);
    return 0;
}

/* Splits an event argument span "<key>" or "<key>/<value>" into the step's
 * two bounded fields. Both are truncated rather than rejected on overflow:
 * an over-long key simply never matches a real event, which surfaces as a
 * clean, logged wait timeout instead of a parse-time abort. */
static void mp6_script_copy_ev_args(MP6ScriptStep *st, const char *span, size_t spanLen)
{
    const char *slash = (const char *)memchr(span, '/', spanLen);
    size_t keyLen = slash ? (size_t)(slash - span) : spanLen;
    size_t valLen = slash ? spanLen - keyLen - 1 : 0;

    if (keyLen >= sizeof(st->evKey)) {
        keyLen = sizeof(st->evKey) - 1;
    }
    memcpy(st->evKey, span, keyLen);
    st->evKey[keyLen] = '\0';

    if (valLen >= sizeof(st->evVal)) {
        valLen = sizeof(st->evVal) - 1;
    }
    if (valLen > 0) {
        memcpy(st->evVal, slash + 1, valLen);
    }
    st->evVal[valLen] = '\0';
}

void mp6_input_script_init(const char *spec)
{
    const char *p = spec;
    printf("[TEST] input-script armed: %s\n", spec);
    while (*p && g_scriptStepCount < MP6_SCRIPT_MAX_STEPS) {
        const char *sep = strchr(p, ';');
        size_t stepLen = sep ? (size_t)(sep - p) : strlen(p);
        const char *colon = (const char *)memchr(p, ':', stepLen);
        if (colon) {
            size_t keyLen = (size_t)(colon - p);
            const char *valStart = colon + 1;
            size_t valLen = stepLen - keyLen - 1;
            if (keyLen == 4 && strncmp(p, "wait", 4) == 0) {
                uint32_t waitFrames;
                if (mp6_parse_u32_span(valStart, valLen, 0, 10000000u, &waitFrames)) {
                    g_script[g_scriptStepCount].type = MP6_SCRIPT_WAIT;
                    g_script[g_scriptStepCount].waitFrames = waitFrames;
                    g_scriptStepCount++;
                } else {
                    printf("[TEST] input-script: invalid wait (expected 0..10000000 ticks)\n");
                }
            } else if (keyLen == 5 && strncmp(p, "press", 5) == 0) {
                g_script[g_scriptStepCount].type = MP6_SCRIPT_PRESS;
                g_script[g_scriptStepCount].button = mp6_script_button_from_name(valStart, valLen);
                g_scriptStepCount++;
            } else if (keyLen == 5 && strncmp(p, "stick", 5) == 0) {
                /* analog-stick tilt step -- see the spec comment above. */
                MP6ScriptStep *st = &g_script[g_scriptStepCount];
                st->type = MP6_SCRIPT_STICK;
                st->button = 0;
                st->stickX = 0;
                st->stickY = 0;
                if (valLen == 2 && strncmp(valStart, "up", 2) == 0) st->stickY = 72;
                else if (valLen == 4 && strncmp(valStart, "down", 4) == 0) st->stickY = -72;
                else if (valLen == 4 && strncmp(valStart, "left", 4) == 0) st->stickX = -72;
                else if (valLen == 5 && strncmp(valStart, "right", 5) == 0) st->stickX = 72;
                else { printf("[TEST] input-script: unrecognized stick direction (len=%zu)\n", valLen); }
                g_scriptStepCount++;
            } else if (keyLen == 6 && strncmp(p, "waitev", 6) == 0) {
                /* waitev:<key>[/<value>] -- see the spec comment above. */
                MP6ScriptStep *st = &g_script[g_scriptStepCount];
                st->type = MP6_SCRIPT_WAITEV;
                st->button = 0;
                mp6_script_copy_ev_args(st, valStart, valLen);
                g_scriptStepCount++;
            } else if (keyLen == 10 && strncmp(p, "pressuntil", 10) == 0) {
                /* pressuntil:<btn>/<key>[/<value>] */
                const char *slash = (const char *)memchr(valStart, '/', valLen);
                if (slash == NULL) {
                    printf("[TEST] input-script: pressuntil needs <button>/<event-key>[/<value>]\n");
                } else {
                    MP6ScriptStep *st = &g_script[g_scriptStepCount];
                    size_t btnLen = (size_t)(slash - valStart);
                    st->type = MP6_SCRIPT_PRESSUNTIL;
                    st->button = mp6_script_button_from_name(valStart, btnLen);
                    mp6_script_copy_ev_args(st, slash + 1, valLen - btnLen - 1);
                    g_scriptStepCount++;
                }
            } else if (keyLen == 6 && strncmp(p, "period", 6) == 0) {
                uint32_t ticks;
                if (mp6_parse_u32_span(valStart, valLen, 1, 100000u, &ticks)) {
                    g_script[g_scriptStepCount].type = MP6_SCRIPT_SET_PERIOD;
                    g_script[g_scriptStepCount].waitFrames = ticks;
                    g_scriptStepCount++;
                } else {
                    printf("[TEST] input-script: invalid period (expected 1..100000 ticks)\n");
                }
            } else if (keyLen == 7 && strncmp(p, "timeout", 7) == 0) {
                uint32_t ticks;
                if (mp6_parse_u32_span(valStart, valLen, 1, 10000000u, &ticks)) {
                    g_script[g_scriptStepCount].type = MP6_SCRIPT_SET_TIMEOUT;
                    g_script[g_scriptStepCount].waitFrames = ticks;
                    g_scriptStepCount++;
                } else {
                    printf("[TEST] input-script: invalid timeout (expected 1..10000000 ticks)\n");
                }
            } else {
                printf("[TEST] input-script: unrecognized step keyword (len=%zu)\n", keyLen);
            }
        }
        if (!sep) break;
        p = sep + 1;
    }
    g_scriptCursor = 0;
    g_scriptWaitRemaining = 0;
    g_scriptActive = (g_scriptStepCount > 0);
    printf("[TEST] input-script: parsed %d step(s)\n", g_scriptStepCount);
    fflush(stdout);
}

/* Called EXACTLY ONCE PER TICK, before the caller computes the PADStatus
 * the game will sample this tick -- advances the script state machine and
 * returns any button(s) that should be latched THIS tick (0 if none, or no
 * script armed at all). Aurora calls it from mp6_pump_keyboard_to_pad();
 * headless calls it from VIWaitForRetrace(), before the post-retrace
 * callback that reads PADRead. Calling it twice in one tick would consume
 * two steps' worth of script, which is why neither caller puts it in
 * PADRead itself (game/sreset.c calls PADRead off the retrace path too). */
static s8 g_scriptTickStickX = 0; /* this tick's scripted analog tilt */
static s8 g_scriptTickStickY = 0;

u16 mp6_input_script_advance(void)
{
    u16 pressedThisTick = 0;
    g_scriptTickStickX = 0;
    g_scriptTickStickY = 0;
    while (g_scriptActive && g_scriptCursor < g_scriptStepCount) {
        MP6ScriptStep *step = &g_script[g_scriptCursor];
        if (step->type == MP6_SCRIPT_WAIT) {
            if (g_scriptWaitRemaining == 0) {
                if (step->waitFrames == 0) {
                    g_scriptCursor++;
                    continue; /* zero-length wait -- no-op separator, move on now */
                }
                g_scriptWaitRemaining = step->waitFrames;
            }
            g_scriptWaitRemaining--;
            if (g_scriptWaitRemaining == 0) {
                g_scriptCursor++;
            }
            break; /* this tick is spent on the wait either way */
        } else if (step->type == MP6_SCRIPT_SET_PERIOD) {
            g_scriptEvPeriod = step->waitFrames;
            g_scriptCursor++;
            continue; /* configuration only -- costs no tick */
        } else if (step->type == MP6_SCRIPT_SET_TIMEOUT) {
            g_scriptEvTimeout = step->waitFrames;
            g_scriptCursor++;
            continue; /* configuration only -- costs no tick */
        } else if (step->type == MP6_SCRIPT_WAITEV || step->type == MP6_SCRIPT_PRESSUNTIL) {
            /* The event-bound steps -- the whole point of this engine (see
             * the spec comment). Both share one condition evaluator; the
             * only difference is that PRESSUNTIL also emits its button on
             * entry and then once per `period` ticks while it waits. */
            bool satisfied;
            if (!g_scriptEvEntered) {
                g_scriptEvEntered = true;
                g_scriptEvBaseSeq = mp6_event_seq();
                g_scriptEvElapsed = 0;
                printf("[EVENT] script.wait=%s num=0 tick=%ld seq=%lu\n",
                       step->evKey, mp6_tick_count, g_scriptEvBaseSeq);
                fflush(stdout);
                if (step->type == MP6_SCRIPT_PRESSUNTIL) {
                    pressedThisTick |= step->button; /* first attempt lands immediately */
                }
            }
            if (step->evVal[0] != '\0') {
                /* Value form asserts a STATE: satisfied the moment the key
                 * holds that value, even if it got there before this step
                 * (a route that says "be in overlay X" is already right if
                 * it is already in overlay X). */
                satisfied = mp6_event_matches(step->evKey, step->evVal) != 0;
            } else {
                /* Bare form asserts an EDGE: only a fire strictly after
                 * this step began counts. */
                satisfied = mp6_event_last_seq(step->evKey) > g_scriptEvBaseSeq;
            }
            if (satisfied) {
                printf("[EVENT] script.satisfied=%s num=%u tick=%ld seq=%lu\n",
                       step->evKey, (unsigned)g_scriptEvElapsed, mp6_tick_count, mp6_event_seq());
                fflush(stdout);
                g_scriptEvEntered = false;
                g_scriptCursor++;
                break; /* the satisfying tick is spent; next step starts next tick */
            }
            g_scriptEvElapsed++;
            if (step->type == MP6_SCRIPT_PRESSUNTIL &&
                g_scriptEvPeriod != 0 && (g_scriptEvElapsed % g_scriptEvPeriod) == 0) {
                pressedThisTick |= step->button;
            }
            if (g_scriptEvElapsed >= g_scriptEvTimeout) {
                /* Deliberately non-fatal: the run must still terminate and
                 * the log must name the exact event it never saw. */
                printf("[EVENT] script.timeout=%s num=%u tick=%ld seq=%lu\n",
                       step->evKey, (unsigned)g_scriptEvElapsed, mp6_tick_count, mp6_event_seq());
                fflush(stdout);
                g_scriptEvEntered = false;
                g_scriptCursor++;
            }
            break; /* this tick is spent waiting either way */
        } else if (step->type == MP6_SCRIPT_STICK) {
            g_scriptTickStickX = step->stickX; /* last stick step this tick wins */
            g_scriptTickStickY = step->stickY;
            g_scriptCursor++;
            /* keep looping: consume any further zero-gap steps too */
        } else {
            pressedThisTick |= step->button;
            g_scriptCursor++;
            /* keep looping: consume any further zero-gap press steps too */
        }
    }
    if (g_scriptActive && g_scriptCursor >= g_scriptStepCount) {
        g_scriptActive = false;
        printf("[TEST] input-script: complete\n");
        fflush(stdout);
    }
    return pressedThisTick;
}

/* This tick's scripted analog tilt, as latched by the advance above. Split
 * out of the button return value because the two go to different PADStatus
 * fields and a caller that has no analog concept can simply not ask. Both
 * outputs are zero unless a stick: step landed on this exact tick. */
void mp6_input_script_stick_get(s8 *stickX, s8 *stickY)
{
    if (stickX != NULL) *stickX = g_scriptTickStickX;
    if (stickY != NULL) *stickY = g_scriptTickStickY;
}

/* Nonzero once mp6_input_script_init() has armed at least one step. The
 * headless PAD path uses it to decide whether to synthesise a status at all,
 * so a run with no --input-script keeps the byte-identical pre-existing
 * behaviour the boot log-diff baseline was recorded against. */
int mp6_input_script_armed(void)
{
    return g_scriptStepCount > 0;
}

/* The script is this run's automation, and these statics are restored with
 * the rest of the image. A savestate opened with MP6_LOAD_STATE keeps the
 * loading run's script instead, so the script can drive the game on from the
 * loaded state: the savestate module copies this out before its commit and
 * back after. */
typedef struct {
    MP6ScriptStep script[MP6_SCRIPT_MAX_STEPS];
    int stepCount, cursor;
    u32 waitRemaining, evElapsed, evPeriod, evTimeout;
    bool active;
} MP6ScriptLatch;

void *mp6_input_script_latch(void)
{
    MP6ScriptLatch *l = (MP6ScriptLatch *)malloc(sizeof(*l));
    if (l == NULL) return NULL;
    memcpy(l->script, g_script, sizeof(g_script));
    l->stepCount = g_scriptStepCount;
    l->cursor = g_scriptCursor;
    l->waitRemaining = g_scriptWaitRemaining;
    l->evElapsed = g_scriptEvElapsed;
    l->evPeriod = g_scriptEvPeriod;
    l->evTimeout = g_scriptEvTimeout;
    l->active = g_scriptActive;
    return l;
}

void mp6_input_script_unlatch(void *latch)
{
    MP6ScriptLatch *l = (MP6ScriptLatch *)latch;
    if (l == NULL) return;
    memcpy(g_script, l->script, sizeof(g_script));
    g_scriptStepCount = l->stepCount;
    g_scriptCursor = l->cursor;
    g_scriptWaitRemaining = l->waitRemaining;
    g_scriptEvElapsed = l->evElapsed;
    g_scriptEvPeriod = l->evPeriod;
    g_scriptEvTimeout = l->evTimeout;
    g_scriptActive = l->active;
    /* The restore replaced the event sequence: a wait in progress re-reads
     * its base from the restored one. */
    g_scriptEvEntered = false;
    g_scriptTickStickX = g_scriptTickStickY = 0;
    free(l);
}
