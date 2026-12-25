/* How late does the tick throttle's idle wait wake?
 *
 * Replays src/gx/aurora_bridge.c's wait (section 8: one precise attempt through
 * mp6_host_sleep_until_ns, else whole-millisecond mp6_host_sleep_ns down to the
 * 2 ms spin window, then a monotonic-clock spin) against a fixed-rate schedule
 * and prints, per run, how far past each deadline the wait returned and how
 * much of the idle window was spent spinning. A tick that is already past its
 * deadline when it reaches the wait never sleeps; those are counted apart
 * (they say the game fell behind, not that a timer woke late).
 *
 *   hostsleep [hz=110] [ticks=1000] [workMs=3.0] [margin|plain]
 *
 * Exit 0 unless the median wake is over 1 ms late (the unit test's loose
 * check; the printed numbers are the real result).
 *
 * Two builds:
 *   - default: links the real host backend (host_win32.c / host_android.c), so
 *     it measures exactly what the game calls.
 *   - -DMP6_SLEEP_STANDALONE (POSIX only): no backend; the three host calls are
 *     rebuilt here from the same clock_nanosleep/nanosleep code host_android.c
 *     uses, plus the real src/host/host_precise_sleep.h. This is the form to
 *     push to a phone or tablet:
 *       $NDK/.../clang -target aarch64-linux-android28 -O2 -DMP6_SLEEP_STANDALONE \
 *           -Isrc/host -Iinclude tests/native/host_sleep_lateness_selftest.c -o hostsleep
 *       adb push hostsleep /data/local/tmp && adb shell /data/local/tmp/hostsleep 110 2000 3.0
 *     Run it once idle and once with MP6_PRECISE_SLEEP=1 to compare the two paths.
 *   "plain" disables the precise attempt (what Android does by default). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef MP6_SLEEP_STANDALONE
#include <errno.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

uint64_t mp6_host_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void mp6_host_sleep_ns(uint64_t ns)
{
    struct timespec ts;
    if (ns == 0) {
        sched_yield();
        return;
    }
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    nanosleep(&ts, NULL);
}

#include "host_precise_sleep.h"

static __thread Mp6PreciseSleep t_preciseSleep;

static void wait_until(int64_t targetNs)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(targetNs / 1000000000ll);
    ts.tv_nsec = (long)(targetNs % 1000000000ll);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

int mp6_host_sleep_until_ns(uint64_t deadlineNs)
{
    if (!mp6_precise_sleep_enabled(0)) return 0; /* the Android default */
    mp6_precise_sleep(&t_preciseSleep, (int64_t)deadlineNs, wait_until);
    return 1;
}
#else
#include "host.h"
long mp6_tick_count; /* the backends' sampler reads the game's tick counter */
#endif

#define SPIN_WINDOW_MS 2.0 /* MP6_TICK_SPIN_WINDOW_MS */

static void spin_hint(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause");
#endif
}

/* The loop in aurora_bridge.c's mp6_tick_throttle, without the replay offers. */
static int64_t idle_wait(int64_t deadline, int usePrecise, int64_t *spunNs)
{
    int preciseTried = !usePrecise, precise = 0;
    int64_t spinStart = 0;
    for (;;) {
        int64_t now = (int64_t)mp6_host_monotonic_ns();
        int64_t remain = deadline - now;
        double remainMs;
        if (remain <= 0) {
            if (spinStart) *spunNs += now - spinStart;
            return now;
        }
        remainMs = (double)remain / 1e6;
        if (!preciseTried) {
            preciseTried = 1;
            precise = mp6_host_sleep_until_ns((uint64_t)deadline);
            if (precise) continue;
        }
        if (remainMs > SPIN_WINDOW_MS && !precise) {
            uint32_t sleepMs = (uint32_t)(remainMs - SPIN_WINDOW_MS);
            mp6_host_sleep_ns(sleepMs > 0 ? (uint64_t)sleepMs * 1000000ull : 0);
        } else {
            if (!spinStart) spinStart = now;
            spin_hint();
        }
    }
}

static int cmp64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    const double hz = argc > 1 ? atof(argv[1]) : 110.0;
    const int ticks = argc > 2 ? atoi(argv[2]) : 1000;
    const double workMs = argc > 3 ? atof(argv[3]) : 3.0;
    const int usePrecise = !(argc > 4 && strcmp(argv[4], "plain") == 0);
    const int64_t period = (int64_t)(1e9 / hz + 0.5);
    int64_t *late, deadline, spunNs = 0, behind = 0, slept = 0, over1 = 0;
    int i, n = 0;
    if (hz <= 0 || ticks <= 0) return 2;
    late = (int64_t *)malloc((size_t)ticks * sizeof *late);
    if (!late) return 2;
#ifdef _WIN32
    mp6_host_init();
#endif
    deadline = (int64_t)mp6_host_monotonic_ns() + period;
    for (i = 0; i < ticks; i++) {
        /* The tick's own work: a busy loop for workMs. */
        int64_t end = (int64_t)mp6_host_monotonic_ns() + (int64_t)(workMs * 1e6);
        while ((int64_t)mp6_host_monotonic_ns() < end) spin_hint();
        if ((int64_t)mp6_host_monotonic_ns() >= deadline) {
            behind++; /* never sleeps: late by the overrun, not by a timer */
        } else {
            int64_t woke = idle_wait(deadline, usePrecise, &spunNs);
            int64_t l = woke - deadline;
            late[n++] = l < 0 ? 0 : l;
            slept++;
            if (l > 1000000) over1++;
        }
        deadline += period;
    }
    qsort(late, (size_t)n, sizeof *late, cmp64);
    printf("hostsleep: %.1f Hz, %d ticks, %.2f ms work, %s\n", hz, ticks, workMs, usePrecise ? "precise attempt on" : "plain nanosleep");
    printf("  %ld ticks reached the wait past their deadline (no sleep), %ld slept\n", (long)behind, (long)slept);
    if (n > 0) {
        printf("  woke late: p50 %.3f ms  p99 %.3f ms  max %.3f ms; %ld over 1 ms\n", late[n / 2] / 1e6,
               late[(int)((n - 1) * 0.99)] / 1e6, late[n - 1] / 1e6, (long)over1);
        printf("  spun %.3f ms per sleeping tick (of a %.2f ms idle window)\n", spunNs / 1e6 / n,
               (double)period / 1e6 - workMs);
    }
    i = n > 0 && late[n / 2] > 1000000;
    free(late);
    return i;
}
