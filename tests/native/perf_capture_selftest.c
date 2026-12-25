#include "host.h"
#include "mp6_boot.h"
#include "mp6_console.h"
#include "mp6_perf.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#endif

#include "selftest_assert.h"

#define MS 1000000LL

long mp6_tick_count;
int mp6_max_ticks, mp6_ticks_unlimited;
static uint64_t now;
static Mp6ConsoleCmdFn command;

uint64_t mp6_host_monotonic_ns(void) { return now; }
int64_t mp6_host_display_vsync_ns(void) { return 0; }

time_t perf_test_time(time_t *out)
{
    const time_t fixed = 1760000000;
    if (out) *out = fixed;
    return fixed;
}

int mp6_host_mkdir(const char *path)
{
#ifdef _WIN32
    const int result = _mkdir(path);
#else
    const int result = mkdir(path, 0755);
#endif
    return result != 0 && errno == EEXIST ? 0 : result;
}

void mp6_symbolize_addr(void *addr, char *out, size_t size)
{
    snprintf(out, size, "process_%u+0x0", (unsigned)((uintptr_t)addr / 16));
}

/* No threads here, as on the web: the capture's resolver runs each job where
 * it is queued, so names and sample reports land in place (and in order). */
void mp6_host_mutex_init(Mp6Mutex *m) { (void)m; }
void mp6_host_mutex_lock(Mp6Mutex *m) { (void)m; }
void mp6_host_mutex_unlock(Mp6Mutex *m) { (void)m; }
int mp6_host_sem_init(Mp6Sem *s)
{
    (void)s;
    return 0;
}
void mp6_host_sem_post(Mp6Sem *s) { (void)s; }
void mp6_host_sem_wait(Mp6Sem *s) { (void)s; }
int mp6_host_sem_wait_until_ns(Mp6Sem *s, uint64_t deadlineNs)
{
    (void)s;
    (void)deadlineNs;
    return 0;
}
int mp6_host_thread_start(void (*fn)(void *), void *arg)
{
    (void)fn;
    (void)arg;
    assert(!"the capture starts no thread when it has no semaphore");
    return -1;
}
void mp6_host_sleep_ns(uint64_t ns) { (void)ns; }

int mp6_console_register(const char *name, const char *help, Mp6ConsoleCmdFn fn)
{
    (void)help;
    assert(strcmp(name, "perf") == 0);
    command = fn;
    return 1;
}

void mp6_console_log(const char *fmt, ...) { (void)fmt; }

static void *process_entry(unsigned index)
{
    return (void *)(uintptr_t)(index * 16);
}

static void tick(long number, uint64_t stamp)
{
    mp6_tick_count = number;
    now = stamp;
    mp6_perf_tick(number);
}

static void test_tick_budget_across_restore(void)
{
    const uint64_t begin = 1000 * MS;
    mp6_ticks_unlimited = 1;
    mp6_perf_scene("menu");
    now = begin;
    mp6_tick_count = 40;
    mp6_perf_tick(39);
    assert(mp6_perf_on);

    now = begin + 16 * MS;
    mp6_tick_count = 41;
    mp6_perf_tick(40);
    now = begin + 32 * MS;
    mp6_tick_count = 5;
    mp6_perf_restore(42, "board");
    mp6_perf_tick(4);
    assert(mp6_perf_on);
    now = begin + 48 * MS;
    mp6_tick_count = 6;
    mp6_perf_tick(5);
    assert(mp6_perf_on);
    now = begin + 64 * MS;
    mp6_tick_count = 7;
    mp6_perf_tick(6);
    assert(!mp6_perf_on);
    assert(!mp6_ticks_unlimited);
}

int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1) {
        test_tick_budget_across_restore();
        return 0;
    }
    const char *start[] = {"perf", "start", "first.mp6perf"};
    const char *stop[] = {"perf", "stop"};
    const long long first = 1000 * MS;
    const long long second = 2000 * MS;
    const long long third = 3000 * MS;

    tick(40, first);
    assert(command != NULL);
    mp6_perf_budget(4 * MS, 16 * MS);
    mp6_perf_scene("opening");
    command(3, start);
    assert(mp6_perf_on);

    mp6_tick_count = 41;
    now = first + 3 * MS;
    mp6_perf_frame(100, 1, 40500);
    assert(!mp6_perf_start("./first.mp6perf"));
    assert(mp6_perf_on);
    now = first + 14 * MS;
    mp6_perf_worker(98, first - 1, first + 2 * MS);
    mp6_perf_worker(99, first + 8 * MS, first + 7 * MS);
    mp6_perf_worker(100, first + 4 * MS, first + 5 * MS);
    mp6_perf_shown(100, first + 4 * MS);
    mp6_perf_shown(101, first + 12 * MS);
    mp6_perf_phases(&(Mp6PerfTickTiming){9 * MS, 2 * MS, MS / 2, MS, MS, 123, 456}, 7);
    tick(41, now);

    for (unsigned index = 1; index <= 300; ++index) {
        mp6_perf_proc_slice(process_entry(index), index * 1000);
    }
    mp6_perf_proc_slice(process_entry(298), 2 * MS);
    mp6_perf_proc_slice(process_entry(299), 3 * MS);
    mp6_perf_proc_slice(process_entry(300), 4 * MS);
    tick(42, first + 70 * MS);
    mp6_perf_proc_slice(process_entry(300), 900000);
    tick(43, first + 71 * MS);

    mp6_perf_scene("menu");
    mp6_perf_proc_slice(process_entry(300), 6000);
    tick(44, first + 72 * MS);
    command(2, stop);
    assert(!mp6_perf_on);
    mp6_perf_stop();

    now = second;
    mp6_tick_count = 50;
    assert(mp6_perf_start("captures/"));
    assert(!mp6_perf_start("missing/capture.mp6perf"));
    assert(mp6_perf_on);
    now = second + 2 * MS;
    mp6_perf_shown(200, second + 1 * MS);
    mp6_perf_proc_slice(process_entry(1), MS);
    tick(51, now);
    /* Restart before this tick completes. */
    mp6_perf_phases(&(Mp6PerfTickTiming){99 * MS}, 99);

    now = third;
    mp6_tick_count = 60;
    assert(mp6_perf_start("captures/"));
    now = third + 12 * MS;
    mp6_perf_budget(8 * MS, 20 * MS);
    now = third + 32 * MS;
    mp6_perf_worker(200, second + MS, third + MS);
    mp6_perf_worker(300, third, third + MS);
    mp6_perf_shown(300, third + MS);
    mp6_perf_shown(301, third + 10 * MS); /* Returned before the budget changed. */
    mp6_perf_shown(302, third + 20 * MS);
    tick(61, now);
    now = third + 50 * MS;
    mp6_perf_phases(&(Mp6PerfTickTiming){18 * MS}, 2);
    tick(62, now);
    mp6_perf_stop();
    assert(!mp6_perf_on);
    return 0;
}
