#include <assert.h>
#define MP6_AURORA_RETAINED_REPLAY 1
static int s_ftLastPose, s_ftLastShowNs, s_ftLastSlotNs, s_ftPairShown, s_ftPairReplayed, s_ftClockNs;
static int s_ftHeldCount, s_latest, s_prev, s_defLatest, s_defPrev, s_replaysThisWindow, s_heldWindow, s_heldShown;
static int s_cur, s_ftTickUndecoded, s_holdPending, s_ftSeedValid;
static struct { int endpointSettled, nativePending; } s_presentOrder;
static int phase, dropped, resets, invalidations, pairs;
static unsigned char WipeCheck(void) { return phase == 1; }
static unsigned char WipeCheckIn(void) { return phase != 0; }
static void aurora_discard_held_frame(void) { ++dropped; }
static void aurora_upscaler_reset(void) { ++resets; }
static void aurora_gx_replay_invalidate(void) { ++invalidations; }
static void fi_pair_cache_invalidate(void) { ++pairs; }
#include "wipe.inc"

int main(void)
{
    const int phases[] = {0, 0, 1, 1, 2, 2, 1, 1, 0, 0, 2, 0};
    int expected = 0;
    for (unsigned i = 0; i < sizeof(phases) / sizeof(phases[0]); ++i) {
        phase = phases[i];
        const int edge = i && phases[i - 1] != phase;
        expected += edge;
        s_latest = s_defLatest = 1;
        s_prev = s_defPrev = 0;
        s_cur = s_ftHeldCount = 2;
        s_ftLastPose = 1000;
        s_heldWindow = s_heldShown = s_presentOrder.endpointSettled = 1;
        s_holdPending = s_ftTickUndecoded = s_ftSeedValid = s_presentOrder.nativePending = 1;
        fi_wipe_boundary();
        assert(dropped == 2 * expected && s_ftHeldCount == (edge ? 0 : 2));
        assert(resets == expected && invalidations == expected && pairs == expected);
        assert(s_ftLastPose == (edge ? -1 : 1000));
        assert(s_latest == (edge ? -1 : 1) && s_prev == (edge ? -1 : 0));
        assert(s_defLatest == s_latest && s_defPrev == s_prev);
        assert(s_heldWindow == !edge && s_heldShown == !edge && s_presentOrder.endpointSettled == !edge);
        assert(s_cur == 2 && s_holdPending && s_ftTickUndecoded && s_ftSeedValid && s_presentOrder.nativePending);
    }
    return 0;
}
