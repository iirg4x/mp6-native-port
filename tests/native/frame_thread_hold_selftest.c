/* Feed the real frame-thread handoff and oldest-image presenter a renderer
 * which cannot accept any new work. Time and device calls are deterministic. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>

typedef struct { int sealed, size, walked, walkOk, tick, posCount; } FiStream;
static FiStream s_streams[] = {{1, 1, 1, 1, 2, 0}};
static int s_latest, s_prev = -1, s_ftHeldCount, s_ftPairShown, s_ftTimedPace;
static long long s_ftHeld[2], s_ftLastPose = -1, s_replayContentMilli;
static int64_t s_ftClockPeriodNs, s_ftLastSlotNs, s_ftLastShowNs, s_ftIdleUntilNs;
static int64_t s_ftCostNs, s_ftRefreshNs = 10, now = 100;
static _Atomic int s_ftParkRequest, s_ftTimeFrames;
static _Atomic long long s_ftTimeFirstWait;
static int s_ftFrames, s_ftHeldShown, s_ftPresentLock, s_ftPresentCount;
enum { FI_FT_PRESENTS = 8 };
static struct { long long seq, content, slot, begun, held; } s_ftPresents[FI_FT_PRESENTS];
static struct { int notReady, sameSlot, heldFirst; } s_ftWhy;
static int room, surface = 1, accept = 1, skip = 1, ui, waits, presents, drops;

static void fi_prepare_window(void) { abort(); }
static int fi_no_interp(void) { return 0; }
static int fi_ft_sync_build_skipped(void) { return skip; }
static void aurora_ui_record_next(void) { ++ui; }
static int aurora_renderer_room(int slots) { assert(slots == 1); return room; }
static int aurora_can_present(void) { return surface; }
static int aurora_wait_replay_ready_keep(uint64_t timeout, int keep) {
    (void)timeout; (void)keep; ++waits;
    return room && surface;
}
static int64_t mp6_host_monotonic_ns(void) { return now; }
static int64_t fi_ft_slot_start(int64_t t) { return t; }
static int64_t aurora_present_free_ns(void) { return 0; }
static int64_t aurora_present_latency_ns(void) { return 1; }
static int aurora_present_held_frame(int64_t when) {
    assert(when == now + 1 && surface);
    presents += accept;
    return accept;
}
static int aurora_discard_held_frame(void) { ++drops; return 1; }
static void mp6_host_mutex_lock(int *lock) { assert(!*lock); *lock = 1; }
static void mp6_host_mutex_unlock(int *lock) { assert(*lock); *lock = 0; }

#include "handoff.inc"

int main(void) {
    s_ftHeld[0] = 1000;
    s_ftHeldCount = 1;
    assert(fi_ft_replay(1) == 0 && ui == 1 && s_ftHeldCount == 1);
    s_ftHeld[1] = 2000;
    s_ftHeldCount = 2;
    room = 1;
    assert(fi_ft_replay(1) == 0 && ui == 2 && s_ftHeldCount == 2);
    room = 0;
    s_ftTimedPace = 1;
    s_ftLastSlotNs = now;
    assert(fi_ft_replay(1) == 0);
    assert(s_ftWhy.sameSlot == 0);
    now += 10;
    surface = 0;
    assert(fi_ft_replay(1) == 0 && s_ftHeldCount == 2 && drops == 0);
    surface = 1;
    for (int tick = 2; tick <= 512; ++tick) {
        s_streams[0].tick = tick;
        s_ftHeld[1] = tick * 1000;
        s_ftHeldCount = 2;
        /* Alternate a full GPU with the game already asking to park. */
        s_ftParkRequest = room = tick & 1;
        assert(fi_ft_replay(1) == 1);
        assert(s_ftHeldCount == 1 && s_ftHeld[0] == tick * 1000);
        assert(s_ftLastPose == (tick - 1) * 1000 && s_ftLastSlotNs == now);
        now += 10;
    }
    assert(waits == 0 && presents == 511 && drops == 0);
    assert(s_ftFrames == 0 && s_ftHeldShown == 0 && s_ftPresentCount == 0 && s_ftTimeFrames == 0);
    s_streams[0].tick = 513;
    s_ftHeldCount = 2;
    s_ftHeld[1] = 513000;
    s_ftLastPose = 512000;
    assert(fi_ft_replay(1) == 0 && drops == 1 && s_ftHeldCount == 1);
    s_streams[0].tick = 514;
    s_ftHeldCount = 2;
    s_ftHeld[1] = 514000;
    accept = 0;
    assert(fi_ft_replay(1) == 0 && drops == 2 && s_ftLastPose == 512000);
    assert(waits == 0 && presents == 511);
    /* A fresh replay still has to acquire the normal renderer resources. */
    room = 0;
    skip = 0;
    assert(fi_ft_replay(1) == 0 && waits == 1);
    room = 1;
    assert(fi_ft_replay(0) == -1 && waits == 2);
    return 0;
}
