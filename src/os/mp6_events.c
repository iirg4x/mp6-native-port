/* MP6 native port -- the game-event bus. See include/mp6_events.h for
 * the full rationale (short version: attach automation input to observed
 * game state, never to guessed tick offsets).
 *
 * This file is deliberately dependency-light: <stdio.h>/<string.h>/
 * <stdlib.h> plus mp6_boot.h for the shared VI tick counter. It links into
 * BOTH build modes -- the headless build is where a byte-stable event
 * transcript is most useful, and the OSReport tap that feeds it lives in
 * shims_manual.c, which is also in both.
 */
#include "mp6_diag.h"
#include "mp6_perf.h"
#include "mp6_events.h"
#include "mp6_boot.h" /* mp6_tick_count -- the shared VI tick */
#include "mp6_diag_probe.h" /* the chronological tail ring -- see mp6_event_post */
#include "mp6_dvd_files.h" /* mp6_dvd_scene_hint: overlay changes drive disc prefetch */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The decomp's own overlay table, consumed as pure data: ovl_table.h is a
 * list of DLL(name) invocations, so redefining DLL() turns it into a string
 * table whose indices are exactly the OMOVL enum values include/game/
 * omovl.h derives from the same file. No decomp source is modified and no
 * overlay id is hard-coded here -- if the table ever changes, this tracks
 * it automatically. */
#define DLL(name) #name,
static const char *const kOvlNames[] = {
#include "ovl_table.h"
};
#undef DLL

#define OVL_NAME_COUNT ((long)(sizeof(kOvlNames) / sizeof(kOvlNames[0])))

/* The instructions screen runs for seconds before its minigame, and the
 * game already knows which one: fetch (and decode ahead) that minigame's
 * files while it shows, not when the minigame starts. */
#include "game/gamework.h"
#include "game/mgdata.h"
#include "game/omovl.h" /* DLL_NONE */
extern void aurora_prewarm_pipeline_scene(uint32_t scene);

void mp6_scene_next(long ovlNo)
{
    if (mp6_event_ovl_name(ovlNo) == NULL) return;
    /* Pipeline scenes are overlay numbers (dll_bridge.c's OSLink). */
    aurora_prewarm_pipeline_scene((uint32_t)ovlNo);
}

static void mp6_event_prefetch_next(const char *started)
{
    unsigned mg = (unsigned)GwSystem.mgNo, i;
    if (started == NULL || strcmp(started, "instdll") != 0) return;
    for (i = 0; i <= mg; i++) {
        if (MgDataTbl[i].ovl == (u16)DLL_NONE) return; /* past the table's end */
    }
    mp6_dvd_scene_prefetch(mp6_event_ovl_name((long)MgDataTbl[mg].ovl));
    mp6_scene_next((long)MgDataTbl[mg].ovl);
}

const char *mp6_event_ovl_name(long ovlNo)
{
    if (ovlNo < 0 || ovlNo >= OVL_NAME_COUNT) {
        return NULL;
    }
    return kOvlNames[ovlNo];
}

void mp6_scene_requested(long ovlNo)
{
    mp6_dvd_scene_hint(mp6_event_ovl_name(ovlNo));
}

void mp6_scene_started(long ovlNo)
{
    const char *name = mp6_event_ovl_name(ovlNo);
    mp6_dvd_scene_hint(name);
    mp6_event_prefetch_next(name);
}

#if MP6_INPUT_SCRIPTS

typedef struct {
    char key[MP6_EVENT_KEY_MAX];
    char sval[MP6_EVENT_VAL_MAX];
    long nval;
    unsigned long seq;   /* seq at last fire; 0 == never fired */
    unsigned long count; /* how many times this key has fired */
} MP6EventSlot;

static MP6EventSlot s_slots[MP6_EVENT_SLOT_MAX];
static int s_slotCount;
static unsigned long s_seq;


unsigned long mp6_event_seq(void)
{
    return s_seq;
}

static MP6EventSlot *slot_find(const char *key)
{
    int i;
    for (i = 0; i < s_slotCount; i++) {
        if (strcmp(s_slots[i].key, key) == 0) {
            return &s_slots[i];
        }
    }
    return NULL;
}

static void copy_bounded(char *dst, size_t dstSz, const char *src)
{
    size_t n;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    n = strlen(src);
    if (n >= dstSz) {
        n = dstSz - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void mp6_event_post(const char *key, long nval, const char *sval)
{
    MP6EventSlot *slot;

    if (key == NULL || key[0] == '\0') {
        return;
    }
    s_seq++;

    slot = slot_find(key);
    if (slot == NULL && s_slotCount < MP6_EVENT_SLOT_MAX) {
        slot = &s_slots[s_slotCount++];
        copy_bounded(slot->key, sizeof(slot->key), key);
        slot->count = 0;
    }
    /* Over MP6_EVENT_SLOT_MAX distinct keys the table stops recording, but
     * the line is still PRINTED -- a log consumer keeps full fidelity even
     * in the (never yet reached) overflow case; only in-process waiting on
     * the overflowed key stops working. Loud rather than silent: */
    if (slot != NULL) {
        copy_bounded(slot->sval, sizeof(slot->sval), sval);
        slot->nval = nval;
        slot->seq = s_seq;
        slot->count++;
    }

}

unsigned long mp6_event_last_seq(const char *key)
{
    MP6EventSlot *slot = (key != NULL) ? slot_find(key) : NULL;
    return (slot != NULL) ? slot->seq : 0u;
}

int mp6_event_matches(const char *key, const char *want)
{
    MP6EventSlot *slot = (key != NULL) ? slot_find(key) : NULL;
    char numBuf[24];

    if (slot == NULL || slot->seq == 0u) {
        return 0;
    }
    if (want == NULL || want[0] == '\0') {
        return 1;
    }
    if (strcmp(slot->sval, want) == 0) {
        return 1;
    }
    /* Numeric spelling, so `ovl.start/123` and `ovl.start/w01dll` are
     * interchangeable for the same event (see the header). */
    snprintf(numBuf, sizeof(numBuf), "%ld", slot->nval);
    return strcmp(numBuf, want) == 0;
}


/* ---------------------------------------------------------------------
 * OSReport tap.
 *
 * The game already narrates its whole overlay/DLL lifecycle through
 * OSReport -- objmain.c prints the overlay it is about to start, objdll.c
 * prints every REL search/link/unlink, selmenu.c prints "SMinit:". Rather
 * than patching decomp source to emit a parallel set of markers, this
 * recognises the wording the game ALREADY uses and republishes it as typed
 * events. Every pattern below is anchored at the start of the line and
 * quoted from the decomp verbatim, so a wording change fails by producing
 * no event (visible immediately as a wait timeout) rather than by silently
 * matching something else.
 * --------------------------------------------------------------------- */

static int starts_with(const char *s, const char *prefix, const char **rest)
{
    size_t n = strlen(prefix);
    if (strncmp(s, prefix, n) != 0) {
        return 0;
    }
    if (rest != NULL) {
        *rest = s + n;
    }
    return 1;
}

/* Copies up to dstSz-1 chars from src, stopping at any of `stops` or at
 * end-of-string/newline. Used to lift a bare token (an overlay filename, a
 * module name) out of the middle of one of the game's own report lines. */
static void token_until(char *dst, size_t dstSz, const char *src, const char *stops)
{
    size_t i = 0;
    while (src[i] != '\0' && src[i] != '\n' && src[i] != '\r' &&
           strchr(stops, src[i]) == NULL && i + 1 < dstSz) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

void mp6_event_scan_line(const char *line)
{
    const char *rest;
    char tok[MP6_EVENT_VAL_MAX];

    if (line == NULL) {
        return;
    }

    /* --- overlay lifecycle (src/game/objmain.c) --------------------- */

    /* omWatchOverlayProc, the single place an overlay actually BECOMES the
     * current one. This is the primary "the game is now in screen X" event. */
    if (starts_with(line, "++++++++++++++++++++ Start New OVL ", &rest)) {
        long ovl = strtol(rest, NULL, 10);
        const char *name = mp6_event_ovl_name(ovl);
        mp6_event_post("ovl.start", ovl, name);
        mp6_perf_scene(name);
        mp6_scene_started(ovl);
        mp6_mem_trace(name ? name : "ovl.start", mp6_tick_count);
        return;
    }
    /* omOvlCallEx -- the REQUEST, several frames before ovl.start (the old
     * overlay still has to tear down first). Waiting on this is how a
     * driver learns its confirm press was accepted, at the earliest
     * possible moment. */
    if (starts_with(line, "objman>Call New Ovl ", &rest)) {
        long ovl = strtol(rest, NULL, 10);
        mp6_event_post("ovl.call", ovl, mp6_event_ovl_name(ovl));
        mp6_scene_requested(ovl);
        return;
    }
    if (starts_with(line, "objman>Ovl Return ", &rest)) {
        mp6_event_post("ovl.return", strtol(rest, NULL, 10), NULL);
        return;
    }
    if (starts_with(line, "OvlKill ", &rest)) {
        mp6_event_post("ovl.kill", strtol(rest, NULL, 10), NULL);
        return;
    }
    /* The overlay's ObjectSetup has returned -- its objects/cameras exist.
     * The closest thing the engine has to "this screen is now built". */
    if (starts_with(line, "objman>ObjectSetup end", NULL)) {
        mp6_event_post("ovl.setup_end", 0, NULL);
        return;
    }

    /* --- REL lifecycle (src/game/objdll.c + src/os/dll_bridge.c) - */

    if (starts_with(line, "Search:dll/", &rest)) {
        token_until(tok, sizeof(tok), rest, ".");
        mp6_event_post("dll.search", 0, tok);
        return;
    }
    if (starts_with(line, "objdll>Link DLL:dll/", &rest)) {
        token_until(tok, sizeof(tok), rest, ".");
        mp6_event_post("dll.link", 0, tok);
        return;
    }
    if (starts_with(line, "objdll>End DLL:dll/", &rest)) {
        token_until(tok, sizeof(tok), rest, ".");
        mp6_event_post("dll.end", 0, tok);
        return;
    }

    /* --- screen-specific readiness markers ------------------------- */

    /* src/REL/selmenuDll/selmenu.c's SMInit. selmenuDll is the developer
     * overlay-select screen and has NO timeout of its own (SMMain waits for
     * input forever), so this is the one screen a driver can enter and then
     * take arbitrarily long in. */
    if (starts_with(line, "SMinit:", NULL)) {
        mp6_event_post("selmenu.ready", 0, NULL);
        return;
    }
    /* selmenu.c's SMExit, printed immediately before its omOvlCallEx. */
    if (starts_with(line, "mgNo=", &rest)) {
        mp6_event_post("selmenu.confirm", strtol(rest, NULL, 10), NULL);
        return;
    }
    /* src/REL/bootDll/boot.c's own diagnostic: the warning screen has
     * reached its input-wait loop, i.e. START is now live. */
    if (starts_with(line, "[MP6-DIAG-WARN] BootWarningExec input-wait", NULL)) {
        mp6_event_post("boot.warning_ready", 0, NULL);
        return;
    }
    if (starts_with(line, "[MP6-BOOT-ROUTE] ", &rest)) {
        token_until(tok, sizeof(tok), rest, "\n");
        mp6_event_post("boot.route", 0, tok);
        return;
    }
    if (starts_with(line, "******* Boot ObjectSetup", NULL)) {
        mp6_event_post("boot.setup", 0, NULL);
        return;
    }

    /* --- W01 (the recovered Towering Treetop overlay) --------------- */

    /* compat/decomp/src/REL/w01Dll/world01.c's own markers, already the
     * contract docs/W01_INTEGRATION.md's pass oracle is written against --
     * republished here so a driver can WAIT on them (e.g. hold the process
     * open until "render", then screenshot) instead of timing the capture. */
    if (starts_with(line, "[W01] ", &rest)) {
        token_until(tok, sizeof(tok), rest, " \n");
        mp6_event_post("w01", 0, tok);
        return;
    }
}
#endif /* MP6_INPUT_SCRIPTS */
