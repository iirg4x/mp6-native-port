/* MP6 native port -- performance capture; see include/mp6_perf.h. */
#ifdef __ANDROID__
#include <sys/system_properties.h> /* the device a capture was made on */
#endif
#include "mp6_perf.h"
#include "mp6_boot.h" /* mp6_tick_count, the tick budget, mp6_symbolize_addr */
#include "mp6_console.h"
#include "host.h"
#ifdef _WIN32
#include "mp6_utf8_file.h"
#endif

#include <stdarg.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mp6_exit.h"
#include "mp6_host_section.h" /* the running process's capture, never a savestate's */

#define PERF_PROC_SLOTS 1024 /* power of two; at most three quarters used */
#define PERF_HITCHES_PER_SECOND 30 /* more than this and the rest are only counted */
#define PERF_FLUSH_TICKS 600

int mp6_perf_on;

typedef struct {
    void *entry;
    long long tickNs, sumNs, maxNs;
    long calls;
    int named, touched;
} PerfProc;

static FILE *s_file;
static char s_path[512];
static char s_scene[48];     /* the current overlay, kept while off too */
static char s_restoredScene[sizeof s_scene];
static char s_wantScene[48]; /* MP6_PERF_SCENE */
static char s_wantPath[512];
static long s_wantTicks;     /* MP6_PERF_TICKS */
static long s_remainingTicks;
static int s_exitAtEnd;
static uint64_t s_t0, s_selfStart, s_lastTickNs, s_sceneNs;
static Mp6PerfTickTiming s_ph;
static long long s_selfNs, s_procTickNs;
static long long s_budgetNs = 16666667, s_tickBudgetNs = 16666667;
static unsigned s_draws;
static int s_sampling; /* threads being sampled: 0, 1 or 7 (game, render worker, frame thread) */
static char s_stackPath[3 * 260]; /* UTF-8 spelling of a Windows path */
static PerfProc s_proc[PERF_PROC_SLOTS];
static int s_procN;
static unsigned long s_unattributedSlices;
static PerfProc *s_touched[PERF_PROC_SLOTS];
static int s_touchedN;
static int s_sceneN;
static int s_hitchId, s_hitchesThisSecond, s_hitchesUnsampled;
static uint64_t s_hitchSecondNs;
static long long s_lastShownNs;
/* Successful presents arrive asynchronously, in presentation-time order.
 * Keep superseded budgets until the reader catches up to their end time. */
static struct PresentBudget { uint64_t until; long long ns; } *s_priorBudgets;
static size_t s_priorCount, s_priorCapacity;

/* The weak defaults: a headless build has no renderer to describe, and only
 * the Windows host has a sampler. */
__attribute__((weak)) void mp6_perf_renderer_capture(int active)
{
    if (active) mp6_perf_line("I renderer=headless gpu_status=unavailable");
}
__attribute__((weak)) void mp6_host_sample_frame_thread_here(void) {}

__attribute__((weak)) int mp6_host_sample_begin(int threads)
{
    (void)threads;
    return 0;
}
__attribute__((weak)) void mp6_host_sample_pause(int paused) { (void)paused; }
__attribute__((weak)) void mp6_host_sample_report(uint64_t fromNs, uint64_t toNs, int thread, int top,
                                                  Mp6SampleEmit emit, void *user)
{
    (void)fromNs;
    (void)toNs;
    (void)thread;
    (void)top;
    (void)emit;
    (void)user;
}

__attribute__((weak)) int mp6_host_sample_export(const char *path, uint64_t fromNs, uint64_t toNs)
{
    (void)path;
    (void)fromNs;
    (void)toNs;
    return 0;
}

int mp6_perf_gpu(void)
{
    static int s_allowed = -1;
    if (!mp6_perf_on) return 0;
    if (s_allowed < 0) {
        const char *env = getenv("MP6_PERF_GPU");
        s_allowed = !(env != NULL && env[0] == '0');
    }
    return s_allowed;
}

void mp6_perf_line(const char *fmt, ...)
{
    va_list ap;
    if (s_file == NULL) return;
    va_start(ap, fmt);
    vfprintf(s_file, fmt, ap);
    va_end(ap);
    fputc('\n', s_file);
}

/* =======================================================================
 * The resolver: everything a capture writes that needs symbol names (H and Q
 * sample reports, A process names) runs on its own thread, never on the
 * thread that records. Symbol lookup is slow and lock-taking (bionic's
 * dladdr holds the linker lock and walks the whole dynamic symbol table of
 * libmp6game.so; one hitch report cost 20+ ms and a load tick's 4.8 s on the
 * tablet), so a recorder that named samples inline made most of the hitches
 * it reported. The recording thread only queues the window (from, to,
 * thread) and later copies the finished text lines into the file; a stop
 * waits for the queue to empty. H, Q and A lines are keyed by hitch id,
 * scene number and address, so they may land after other records. On
 * Android the same thread reads the GPU and CPU clocks once a second (P).
 * Where the platform has no threads (web) a job runs where it is queued.
 * ======================================================================= */
#define PERF_JOBS 4096

typedef struct PerfJob {
    char kind;          /* 'H' hitch, 'Q' scene, 'A' process name, '!' stop barrier */
    signed char thread; /* H, Q: 0 game, 1 render worker, 2 frame thread */
    short top;
    int id;             /* H: hitch id, Q: scene number */
    uint64_t fromNs, toNs;
    void *addr;         /* A */
} PerfJob;

typedef struct PerfText {
    char *p;
    size_t len, cap;
} PerfText;

static Mp6Mutex s_resolveLock;
static Mp6Sem s_resolveWake, s_resolveDone;
static int s_resolver; /* 0 not started, 1 running, -1 no thread: jobs run inline */
/* Under s_resolveLock: */
static PerfJob s_jobs[PERF_JOBS];
static unsigned s_jobHead, s_jobTail;
static PerfText s_resolved;     /* finished lines waiting for the recording thread */
static int s_clockOn;           /* a capture is open: sample the clocks */
static unsigned s_clockGen;     /* which capture (new I lines for each) */
static uint64_t s_clockT0;
/* Recording thread only: */
static PerfText s_drain;
static unsigned long s_jobsDropped;
/* Resolver thread only; read by the stop after its barrier: */
static unsigned long s_resolveJobs;
static long long s_resolveNs, s_resolveMaxNs;

static void perf_text_append(PerfText *t, const char *s, size_t n)
{
    if (t->len + n > t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 4096;
        while (cap < t->len + n) cap *= 2;
        char *p = realloc(t->p, cap);
        if (!p) return; /* out of memory: the line is lost, the capture goes on */
        t->p = p;
        t->cap = cap;
    }
    memcpy(t->p + t->len, s, n);
    t->len += n;
}

static void perf_text_printf(PerfText *t, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n > sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    perf_text_append(t, line, (size_t)n);
}

typedef struct PerfEmit {
    PerfText *out;
    const char *prefix;
} PerfEmit;

static void perf_sample_emit(void *user, long count, long total, const char *name)
{
    const PerfEmit *e = (const PerfEmit *)user;
    perf_text_printf(e->out, "%s %ld %ld %s", e->prefix, count, total, name);
}

static void perf_job_run(const PerfJob *job, PerfText *out)
{
    char prefix[32];
    PerfEmit emit = { out, prefix };
    if (job->kind == 'H' || job->kind == 'Q') {
        snprintf(prefix, sizeof prefix, "%c %d %c", job->kind, job->id, "grf"[job->thread]);
        mp6_host_sample_report(job->fromNs, job->toNs, job->thread, job->top, perf_sample_emit, &emit);
    } else if (job->kind == 'A') {
        char sym[256];
        char *cut;
        sym[0] = '\0';
        mp6_symbolize_addr(job->addr, sym, sizeof(sym));
        cut = strchr(sym, '+'); /* "func+0xNN (file:line)" */
        if (cut != NULL) *cut = '\0';
        if (sym[0] != '\0' && sym[0] != '<') {
            perf_text_printf(out, "A %llx %s", (unsigned long long)(uintptr_t)job->addr, sym);
        }
    }
}

/* ---- Clock telemetry (P records) -------------------------------------
 * Android: the GPU clock and load the kernel's GPU driver exports
 * (/sys/kernel/gpu, Samsung/MediaTek and Exynos) and each CPU policy's
 * current frequency, once a second on the resolver thread. A file the app
 * may not read (SELinux) is said once in an I line, never retried in a loop.
 * MP6_PERF_CLOCK_ROOT=<folder> reads the same tree under that folder instead
 * of /, on any platform (a test lever: a fake sysfs on the PC). */
#define PERF_CLOCK_POLICIES 16

typedef struct PerfClock {
    char root[256];
    int gpuClock, gpuBusy, gpuMax;  /* 1 readable */
    int policies[PERF_CLOCK_POLICIES], policyN;
    uint64_t nextNs;
    unsigned gen;
} PerfClock;

static int perf_clock_read(const PerfClock *c, const char *rel, long *value, int *err)
{
    char path[512], buf[64];
    FILE *f;
    size_t n;
    snprintf(path, sizeof path, "%s%s", c->root, rel);
    f = fopen(path, "rb");
    if (!f) {
        *err = errno ? errno : ENOENT;
        return 0;
    }
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    for (char *p = buf; *p; ++p) { /* "1300", "35 %", "gpu_clock: 1300 MHz" */
        if (*p >= '0' && *p <= '9') {
            *value = strtol(p, NULL, 10);
            return 1;
        }
    }
    *err = n ? EINVAL : EIO;
    return 0;
}

static const char *perf_errno_name(int err)
{
    switch (err) {
    case EACCES: return "EACCES";
    case EPERM: return "EPERM";
    case ENOENT: return "ENOENT";
    case EINVAL: return "EINVAL";
    case EIO: return "EIO";
    default: return "error";
    }
}

static const char *perf_clock_root(void)
{
    const char *root = getenv("MP6_PERF_CLOCK_ROOT");
    if (root && root[0]) return root;
#ifdef __ANDROID__
    return "";
#else
    return NULL;
#endif
}

/* A new capture: which files answer, their ranges, once, as I lines. */
static void perf_clock_open(PerfClock *c, PerfText *out)
{
    const char *root = perf_clock_root();
    long v, lo, hi;
    int err = 0, err2 = 0;
    char line[400];
    size_t used;
    c->gpuClock = c->gpuBusy = c->gpuMax = 0;
    c->policyN = 0;
    c->root[0] = '\0';
    if (!root) return;
    snprintf(c->root, sizeof c->root, "%s", root);
    c->gpuClock = perf_clock_read(c, "/sys/kernel/gpu/gpu_clock", &v, &err);
    c->gpuBusy = perf_clock_read(c, "/sys/kernel/gpu/gpu_busy", &v, &err2);
    if (c->gpuClock) {
        used = (size_t)snprintf(line, sizeof line, "I clock_gpu=sysfs gpu_busy=%s",
                                c->gpuBusy ? "sysfs" : perf_errno_name(err2));
        if (perf_clock_read(c, "/sys/kernel/gpu/gpu_min_clock", &lo, &err) && used < sizeof line)
            used += (size_t)snprintf(line + used, sizeof line - used, " gpu_min_mhz=%ld", lo);
        c->gpuMax = perf_clock_read(c, "/sys/kernel/gpu/gpu_max_clock", &hi, &err);
        if (c->gpuMax && used < sizeof line)
            used += (size_t)snprintf(line + used, sizeof line - used, " gpu_max_mhz=%ld", hi);
        perf_text_printf(out, "%s", line);
    } else {
        perf_text_printf(out, "I clock_gpu=unreadable gpu_clock_error=%s", perf_errno_name(err));
    }
    used = (size_t)snprintf(line, sizeof line, "I clock_cpu=");
    for (int i = 0; i < PERF_CLOCK_POLICIES && c->policyN < PERF_CLOCK_POLICIES; ++i) {
        char rel[96];
        snprintf(rel, sizeof rel, "/sys/devices/system/cpu/cpufreq/policy%d/scaling_cur_freq", i);
        if (!perf_clock_read(c, rel, &v, &err)) continue;
        c->policies[c->policyN++] = i;
        if (used < sizeof line)
            used += (size_t)snprintf(line + used, sizeof line - used, "%s%d", c->policyN > 1 ? "," : "", i);
    }
    if (c->policyN == 0) {
        perf_text_printf(out, "I clock_cpu=unreadable");
    } else {
        for (int k = 0; k < c->policyN; ++k) {
            char rel[96];
            snprintf(rel, sizeof rel, "/sys/devices/system/cpu/cpufreq/policy%d/cpuinfo_min_freq", c->policies[k]);
            if (!perf_clock_read(c, rel, &lo, &err)) continue;
            snprintf(rel, sizeof rel, "/sys/devices/system/cpu/cpufreq/policy%d/cpuinfo_max_freq", c->policies[k]);
            if (!perf_clock_read(c, rel, &hi, &err)) continue;
            if (used < sizeof line)
                used += (size_t)snprintf(line + used, sizeof line - used, " cpu%d_range_mhz=%ld-%ld",
                                         c->policies[k], lo / 1000, hi / 1000);
        }
        perf_text_printf(out, "%s", line);
    }
}

/* P t gpu_mhz=.. gpu_busy=.. gpu_max_mhz=.. cpu<policy>=<MHz> ... */
static void perf_clock_sample(PerfClock *c, uint64_t t, PerfText *out)
{
    char line[400];
    size_t used;
    long v;
    int err, any = 0;
    if (!c->gpuClock && !c->policyN) return;
    used = (size_t)snprintf(line, sizeof line, "P %llu", (unsigned long long)t);
    if (c->gpuClock && perf_clock_read(c, "/sys/kernel/gpu/gpu_clock", &v, &err)) {
        used += (size_t)snprintf(line + used, sizeof line - used, " gpu_mhz=%ld", v);
        any = 1;
    }
    if (c->gpuBusy && perf_clock_read(c, "/sys/kernel/gpu/gpu_busy", &v, &err) && used < sizeof line)
        used += (size_t)snprintf(line + used, sizeof line - used, " gpu_busy=%ld", v);
    if (c->gpuMax && perf_clock_read(c, "/sys/kernel/gpu/gpu_max_clock", &v, &err) && used < sizeof line)
        used += (size_t)snprintf(line + used, sizeof line - used, " gpu_max_mhz=%ld", v);
    for (int k = 0; k < c->policyN && used < sizeof line; ++k) {
        char rel[96];
        snprintf(rel, sizeof rel, "/sys/devices/system/cpu/cpufreq/policy%d/scaling_cur_freq", c->policies[k]);
        if (!perf_clock_read(c, rel, &v, &err)) continue;
        used += (size_t)snprintf(line + used, sizeof line - used, " cpu%d=%ld", c->policies[k], v / 1000);
        any = 1;
    }
    if (any) perf_text_printf(out, "%s", line);
}

/* Hand finished lines to the recording thread. */
static void perf_resolved_publish(PerfText *text)
{
    if (text->len == 0) return;
    mp6_host_mutex_lock(&s_resolveLock);
    if (s_resolved.len == 0) { /* usually: swap, no copy */
        PerfText t = s_resolved;
        s_resolved = *text;
        *text = t;
    } else {
        perf_text_append(&s_resolved, text->p, text->len);
    }
    text->len = 0;
    mp6_host_mutex_unlock(&s_resolveLock);
}

static void perf_resolver_main(void *unused)
{
    static PerfJob batch[256];
    PerfText text = { NULL, 0, 0 };
    PerfClock clock;
    unsigned statsGen = 0;
    (void)unused;
    memset(&clock, 0, sizeof clock);
    for (;;) {
        uint64_t now = mp6_host_monotonic_ns();
        unsigned n = 0, gen;
        int clockOn;
        uint64_t t0;
        mp6_host_sem_wait_until_ns(&s_resolveWake, clock.nextNs > now ? clock.nextNs : now + 1000000000ull);
        do {
            mp6_host_mutex_lock(&s_resolveLock);
            for (n = 0; s_jobTail != s_jobHead && n < sizeof batch / sizeof batch[0]; ++n) {
                batch[n] = s_jobs[s_jobTail % PERF_JOBS];
                s_jobTail++;
            }
            clockOn = s_clockOn;
            gen = s_clockGen;
            t0 = s_clockT0;
            mp6_host_mutex_unlock(&s_resolveLock);
            if (gen != statsGen) { /* a stop waits for its barrier before the next start */
                statsGen = gen;
                s_resolveJobs = 0;
                s_resolveNs = s_resolveMaxNs = 0;
            }
            for (unsigned i = 0; i < n; ++i) {
                if (batch[i].kind == '!') {
                    perf_resolved_publish(&text);
                    mp6_host_sem_post(&s_resolveDone);
                    continue;
                }
                const uint64_t start = mp6_host_monotonic_ns();
                perf_job_run(&batch[i], &text);
                const long long ns = (long long)(mp6_host_monotonic_ns() - start);
                s_resolveJobs++;
                s_resolveNs += ns;
                if (ns > s_resolveMaxNs) s_resolveMaxNs = ns;
            }
            perf_resolved_publish(&text);
        } while (n == sizeof batch / sizeof batch[0]);
        if (clockOn) {
            now = mp6_host_monotonic_ns();
            if (clock.gen != gen) {
                clock.gen = gen;
                perf_clock_open(&clock, &text);
                clock.nextNs = 0;
            }
            if (now >= clock.nextNs) {
                perf_clock_sample(&clock, now - t0, &text);
                clock.nextNs = now + 1000000000ull;
            }
            perf_resolved_publish(&text);
        } else {
            clock.nextNs = 0;
        }
    }
}

static void perf_resolver_start(void)
{
    if (s_resolver != 0) return;
    s_resolver = -1;
    mp6_host_mutex_init(&s_resolveLock);
    if (!mp6_host_sem_init(&s_resolveWake) || !mp6_host_sem_init(&s_resolveDone)) return;
    if (mp6_host_thread_start(perf_resolver_main, NULL) != 0) return;
    s_resolver = 1;
}

/* The recording thread: queue one job (no lookup, no I/O). */
static void perf_job_queue(const PerfJob *job)
{
    if (s_resolver != 1) { /* no thread: the old inline path */
        PerfText text = { NULL, 0, 0 };
        perf_job_run(job, &text);
        if (text.len && s_file) fwrite(text.p, 1, text.len, s_file);
        free(text.p);
        return;
    }
    mp6_host_mutex_lock(&s_resolveLock);
    const int room = s_jobHead - s_jobTail < PERF_JOBS;
    if (room) s_jobs[s_jobHead++ % PERF_JOBS] = *job;
    mp6_host_mutex_unlock(&s_resolveLock);
    if (room) mp6_host_sem_post(&s_resolveWake);
    else s_jobsDropped++;
}

/* The recording thread: write what the resolver finished. */
static void perf_resolved_drain(void)
{
    if (s_resolver != 1 || s_file == NULL) return;
    mp6_host_mutex_lock(&s_resolveLock);
    if (s_resolved.len != 0) {
        PerfText t = s_drain;
        s_drain = s_resolved;
        s_resolved = t;
    }
    mp6_host_mutex_unlock(&s_resolveLock);
    if (s_drain.len) {
        fwrite(s_drain.p, 1, s_drain.len, s_file);
        s_drain.len = 0;
    }
}

/* A stop: every queued job done and written. */
static void perf_resolver_finish(void)
{
    const PerfJob barrier = { '!', 0, 0, 0, 0, 0, NULL };
    if (s_resolver != 1) return;
    mp6_host_mutex_lock(&s_resolveLock);
    s_clockOn = 0;
    mp6_host_mutex_unlock(&s_resolveLock);
    for (;;) {
        mp6_host_mutex_lock(&s_resolveLock);
        const int room = s_jobHead - s_jobTail < PERF_JOBS;
        if (room) s_jobs[s_jobHead++ % PERF_JOBS] = barrier;
        mp6_host_mutex_unlock(&s_resolveLock);
        mp6_host_sem_post(&s_resolveWake);
        if (room) break;
        mp6_host_sleep_ns(1000000);
    }
    mp6_host_sem_wait(&s_resolveDone);
    perf_resolved_drain();
    mp6_perf_line("I resolver_jobs=%lu resolver_ms=%.1f resolver_max_ms=%.2f resolver_dropped=%lu", s_resolveJobs,
                  s_resolveNs / 1e6, s_resolveMaxNs / 1e6, s_jobsDropped);
}

/* A hitch between two mp6_host_monotonic_ns times: its record and, sampled,
 * what each thread was doing inside it (named later, by the resolver). */
static void perf_hitch(const char *kind, long tick, uint64_t fromNs, uint64_t toNs)
{
    int thread;
    if (toNs > s_hitchSecondNs + 1000000000ull) {
        s_hitchSecondNs = toNs;
        s_hitchesThisSecond = 0;
    }
    s_hitchId++;
    mp6_perf_line("K %d %ld %lld %lld %s", s_hitchId, tick, (long long)(fromNs - s_t0),
                  (long long)(toNs - s_t0), kind);
    if (!s_sampling) return;
    if (++s_hitchesThisSecond > PERF_HITCHES_PER_SECOND) {
        s_hitchesUnsampled++;
        return;
    }
    for (thread = 0; thread < 3; thread++) {
        if (!(s_sampling >> thread & 1)) continue;
        /* One sample is about 1 ms: reach one back, so a short hitch has any. */
        const PerfJob job = { 'H', (signed char)thread, 6, s_hitchId, fromNs - 1500000, toNs, NULL };
        perf_job_queue(&job);
    }
}

long long mp6_perf_frame_budget_ns(void) { return s_budgetNs; }

void mp6_perf_budget(long long frameNs, long long tickNs)
{
    if (frameNs <= 0 || tickNs <= 0 || (frameNs == s_budgetNs && tickNs == s_tickBudgetNs)) return;
    if (s_file) {
        const uint64_t now = mp6_host_monotonic_ns();
        if (s_priorCount && s_lastShownNs >= (long long)s_priorBudgets[s_priorCount - 1].until)
            s_priorCount = 0;
        if (s_priorCount == s_priorCapacity) {
            const size_t capacity = s_priorCapacity ? s_priorCapacity * 2 : 4;
            struct PresentBudget *budgets = realloc(s_priorBudgets, capacity * sizeof *budgets);
            if (budgets) {
                s_priorBudgets = budgets;
                s_priorCapacity = capacity;
            }
        }
        if (s_priorCount < s_priorCapacity)
            s_priorBudgets[s_priorCount++] = (struct PresentBudget){now, s_budgetNs};
        mp6_perf_line("B %ld %llu %lld %lld", mp6_tick_count, (unsigned long long)(now - s_t0),
                      frameNs, tickNs);
    }
    s_budgetNs = frameNs;
    s_tickBudgetNs = tickNs;
}

void mp6_perf_shown(unsigned long long seq, long long presentNs)
{
    if (presentNs < (long long)s_t0) return;
    mp6_perf_line("D %llu %lld", seq, presentNs - (long long)s_t0);
    long long budget = s_budgetNs;
    for (size_t i = s_priorCount; i && (uint64_t)presentNs < s_priorBudgets[i - 1].until; --i)
        budget = s_priorBudgets[i - 1].ns;
    if (s_lastShownNs != 0 && presentNs - s_lastShownNs > budget + budget / 2) {
        perf_hitch("frame", mp6_tick_count, (uint64_t)s_lastShownNs, (uint64_t)presentNs);
    }
    s_lastShownNs = presentNs;
}

void mp6_perf_worker(unsigned long long seq, long long startNs, long long endNs)
{
    if (startNs < (long long)s_t0 || endNs < startNs) return;
    mp6_perf_line("W %llu %lld %lld", seq, startNs - (long long)s_t0, endNs - (long long)s_t0);
}

void mp6_perf_present_detail(unsigned long long seq, long long acquireStartNs, long long acquireEndNs,
                             long long presentCallNs)
{
    const long long t0 = (long long)s_t0;
    if (acquireStartNs < t0) return;
    mp6_perf_line("Z %llu %lld %lld %lld", seq, acquireStartNs - t0, acquireEndNs - t0,
                  presentCallNs > t0 ? presentCallNs - t0 : 0LL);
}

void mp6_perf_ft_frame(unsigned long long seq, long long slotNs, long long beginNs, int kind)
{
    const long long t0 = (long long)s_t0;
    if (!mp6_perf_on || beginNs < t0) return;
    mp6_perf_line("O %llu %lld %lld %d", seq, slotNs > t0 ? slotNs - t0 : 0LL, beginNs - t0, kind);
}

static PerfProc *perf_proc(void *entry)
{
    unsigned i = (unsigned)(((uintptr_t)entry >> 4) * 2654435761u) & (PERF_PROC_SLOTS - 1);
    for (;; i = (i + 1) & (PERF_PROC_SLOTS - 1)) {
        if (s_proc[i].entry == entry) return &s_proc[i];
        if (s_proc[i].entry == NULL) {
            if (s_procN >= PERF_PROC_SLOTS * 3 / 4) return NULL;
            s_procN++;
            s_proc[i].entry = entry;
            return &s_proc[i];
        }
    }
}

void mp6_perf_proc_slice(void *entry, long long ns)
{
    if (ns < 0) return;
    s_procTickNs += ns;
    PerfProc *p = perf_proc(entry);
    if (p == NULL) {
        ++s_unattributedSlices;
        return;
    }
    if (!p->touched) {
        p->touched = 1;
        s_touched[s_touchedN++] = p;
    }
    p->tickNs += ns;
    p->sumNs += ns;
    p->calls++;
}

/* The scene that is ending: its processes, their names, its sampled
 * functions. Runs at a scene change or at the end, never inside a scene.
 * Names and sample reports go to the resolver. */
static void perf_scene_totals(void)
{
    int i, thread;
    for (i = 0; i < PERF_PROC_SLOTS; i++) {
        PerfProc *p = &s_proc[i];
        if (p->entry == NULL) continue;
        if (!p->named) {
            const PerfJob job = { 'A', 0, 0, 0, 0, 0, p->entry };
            p->named = 1;
            perf_job_queue(&job);
        }
        if (p->calls == 0) continue;
        mp6_perf_line("E %llx %ld %lld %lld", (unsigned long long)(uintptr_t)p->entry, p->calls, p->sumNs,
                      p->maxNs);
        p->calls = 0;
        p->sumNs = p->maxNs = 0;
    }
    for (thread = 0; thread < 3 && s_sceneN > 0; thread++) {
        if (!(s_sampling >> thread & 1)) continue;
        const PerfJob job = { 'Q', (signed char)thread, 40, s_sceneN - 1, s_sceneNs, mp6_host_monotonic_ns(), NULL };
        perf_job_queue(&job);
    }
    if (s_hitchesUnsampled != 0) {
        mp6_perf_line("I hitches_unsampled=%d", s_hitchesUnsampled);
    }
}

static void perf_scene_begin(long tick)
{
    perf_scene_totals();
    s_sceneNs = mp6_host_monotonic_ns();
    if (s_scene[0] == '\0') return;
    s_sceneN++;
    mp6_perf_line("S %ld %llu %s", tick, (unsigned long long)(s_sceneNs - s_t0), s_scene);
    fflush(s_file);
}

static void perf_end_run(void)
{
    mp6_max_ticks = (int)(mp6_tick_count + 1);
    mp6_ticks_unlimited = 0;
}

void mp6_perf_scene(const char *name)
{
    snprintf(s_scene, sizeof(s_scene), "%s", name != NULL ? name : "?");
    if (mp6_perf_on) {
        if (s_exitAtEnd && s_wantScene[0] != '\0') {
            mp6_perf_stop();
            perf_end_run();
            return;
        }
        perf_scene_begin(mp6_tick_count);
    } else if (s_wantScene[0] != '\0' && strcmp(s_wantScene, s_scene) == 0 && s_wantPath[0] != '\0') {
        mp6_perf_start(s_wantPath);
        s_wantPath[0] = '\0';
    }
}

void mp6_perf_restore(long previousTick, const char *scene)
{
    if (!scene) scene = "?";
    if (mp6_perf_on) {
        mp6_perf_line("L %ld %ld %llu", previousTick, mp6_tick_count,
                      (unsigned long long)(mp6_host_monotonic_ns() - s_t0));
        /* The pending tick row and its process totals belong to the old scene.
         * The next one starts with the restored tick counter and scene. */
        if (strcmp(scene, s_scene) != 0) snprintf(s_restoredScene, sizeof s_restoredScene, "%s", scene);
    } else if (strcmp(scene, s_scene) != 0) {
        mp6_perf_scene(scene);
    }
}

void mp6_perf_frame(unsigned long long seq, int replay, long long contentMilli)
{
    mp6_perf_line("F %llu %llu %d %lld %ld", (unsigned long long)(mp6_host_monotonic_ns() - s_t0), seq,
                  replay, contentMilli, mp6_tick_count);
}

void mp6_perf_phases(const Mp6PerfTickTiming *timing, unsigned draws)
{
    s_selfStart = mp6_host_monotonic_ns();
    s_ph = *timing;
    s_draws = draws;
}

/* The three processes that took the most of a tick that ran over. */
static void perf_slow_tick(long tick)
{
    PerfProc *top[3] = { NULL, NULL, NULL };
    int i, k;
    for (i = 0; i < s_touchedN; i++) {
        PerfProc *p = s_touched[i];
        for (k = 0; k < 3 && p != NULL; k++) {
            if (top[k] == NULL || p->tickNs > top[k]->tickNs) {
                PerfProc *lower = top[k];
                top[k] = p;
                p = lower;
            }
        }
    }
    for (k = 0; k < 3 && top[k] != NULL && top[k]->tickNs >= s_tickBudgetNs / 8; k++) {
        mp6_perf_line("X %ld %lld %llx", tick, top[k]->tickNs, (unsigned long long)(uintptr_t)top[k]->entry);
    }
}

static void perf_cmd(int argc, const char *const *argv)
{
    if (argc >= 2 && strcmp(argv[1], "stop") == 0) {
        if (s_file == NULL) {
            mp6_console_log("perf: not capturing");
        } else {
            mp6_perf_stop();
            mp6_console_log("perf: saved %s", s_path);
        }
    } else if (argc >= 2 && strcmp(argv[1], "start") == 0) {
        if (mp6_perf_start(argc >= 3 ? argv[2] : "./")) {
            mp6_console_log("perf: capturing to %s", s_path);
        } else {
            mp6_console_log("perf: cannot write %s", argc >= 3 ? argv[2] : "./");
        }
    } else {
        mp6_console_log(s_file != NULL ? "perf: capturing to %s" : "perf: off%s", s_file != NULL ? s_path : "");
        mp6_console_log("perf start [file] | perf stop -- report with tools/perf.py");
    }
}

static void perf_boot(void)
{
    const char *path = getenv("MP6_PERF");
    const char *scene = getenv("MP6_PERF_SCENE");
    const char *ticks = getenv("MP6_PERF_TICKS");
    mp6_console_register("perf", "perf start [file] | perf stop -- capture per-tick timings for tools/perf.py",
                         perf_cmd);
    if (path == NULL || path[0] == '\0') return;
    s_wantTicks = (ticks != NULL) ? atol(ticks) : 0;
    s_exitAtEnd = 1;
    if (scene != NULL) snprintf(s_wantScene, sizeof(s_wantScene), "%s", scene);
    if (s_wantScene[0] != '\0' && strcmp(s_wantScene, s_scene) != 0) {
        snprintf(s_wantPath, sizeof(s_wantPath), "%s", path);
    } else {
        mp6_perf_start(path);
    }
}

void mp6_perf_tick(long tick)
{
    static int s_booted;
    uint64_t start;
    long long cpu;
    int i;
    if (!s_booted) {
        s_booted = 1;
        perf_boot();
        return; /* nothing was measured for this tick */
    }
    if (!mp6_perf_on) return;
    start = mp6_host_monotonic_ns();
    cpu = (s_ph.game > s_selfNs ? s_ph.game - s_selfNs : 0) + s_ph.endFrame + s_ph.seal + s_ph.viPost;
    if (cpu < s_procTickNs) cpu = s_procTickNs; /* headless: processes are all it has */
    if (cpu > s_tickBudgetNs) {
        perf_slow_tick(tick);
        if (s_lastTickNs != 0) perf_hitch("tick", tick, s_lastTickNs, start);
    }
    for (i = 0; i < s_touchedN; i++) {
        PerfProc *p = s_touched[i];
        if (p->tickNs > p->maxNs) p->maxNs = p->tickNs;
        p->tickNs = 0;
        p->touched = 0;
    }
    s_touchedN = 0;
    fprintf(s_file, "T %ld %llu %lld %lld %lld %lld %lld %lld %lld %lld %u %lld\n", tick,
            (unsigned long long)(start - s_t0), s_ph.game, s_ph.endFrame, s_ph.overlay, s_ph.seal,
            s_ph.viPost, s_ph.late, s_ph.slack,
            s_procTickNs, s_draws, s_selfNs);
    perf_resolved_drain(); /* what the resolver named since the last tick */
    {
        const long long vblank = (long long)mp6_host_display_vsync_ns();
        if (vblank > (long long)s_t0) fprintf(s_file, "M %lld\n", vblank - (long long)s_t0);
    }
    memset(&s_ph, 0, sizeof(s_ph));
    s_procTickNs = 0;
    s_draws = 0;
    s_lastTickNs = start;
    if (s_restoredScene[0]) {
        mp6_perf_scene(s_restoredScene);
        s_restoredScene[0] = '\0';
        if (!mp6_perf_on) return;
    }
    if (s_remainingTicks > 0 && --s_remainingTicks == 0) {
        mp6_perf_stop();
        perf_end_run();
        return;
    }
    /* A crash or a kill loses what is still buffered: keep that short. */
    if (tick % PERF_FLUSH_TICKS == 0) fflush(s_file);
    /* Everything the capture did since the phases were taken lands in the
     * next tick's game slice; the next T line says how much that was. */
    s_selfNs = (long long)(mp6_host_monotonic_ns() - (s_selfStart != 0 ? s_selfStart : start));
    s_selfStart = 0;
}

static int perf_capture_path(char *target, size_t capacity, const char *path)
{
    const char *base = getenv("MP6_HOST_BASE");
    int length;
    if (path == NULL || !path[0]) return 0;
    const int absolute = path[0] == '/' || path[0] == '\\' || path[1] == ':';
    if (!absolute && base != NULL && base[0] != '\0') {
        length = snprintf(target, capacity, "%s/%s", base, path);
    } else {
        length = snprintf(target, capacity, "%s", path);
    }
    return length > 0 && (size_t)length < capacity ? length : 0;
}

static void perf_capture_stack_path(void)
{
    s_stackPath[0] = '\0';
#ifdef _WIN32
    const wchar_t *stacks = _wgetenv(L"MP6_PERF_STACKS");
    char path[sizeof s_stackPath];
    if (!stacks || !stacks[0]) return;
    if (s_sampling && mp6_wide_to_utf8_path(stacks, path, sizeof path) == 0 &&
        perf_capture_path(s_stackPath, sizeof s_stackPath, path)) return;
    s_stackPath[0] = '\0';
    fprintf(stderr, "[MP6-PERF] CPU stacks require an active sampler and a valid output path\n");
#else
    const char *stacks = getenv("MP6_PERF_STACKS");
    if (stacks && stacks[0]) fprintf(stderr, "[MP6-PERF] CPU stack export is available on Windows\n");
#endif
}

static int s_defaultSample;

void mp6_perf_default_sample(int mode)
{
    s_defaultSample = mode < 0 ? 0 : mode > 2 ? 2 : mode;
}

const char *mp6_perf_path(void)
{
    return s_file != NULL ? s_path : "";
}

int mp6_perf_start(const char *path)
{
    static int s_atexit;
    const char *sample = getenv("MP6_PERF_SAMPLE");
    char defaultSample[2] = { (char)('0' + s_defaultSample), '\0' };
    char target[sizeof s_path];
    int length = perf_capture_path(target, sizeof target, path);
    if (length == 0) return 0;
    FILE *file;
    if (target[length - 1] == '/' || target[length - 1] == '\\') {
        time_t now = time(NULL);
        struct tm *local = localtime(&now);
        char stamp[32];
        if (!local || !strftime(stamp, sizeof stamp, "play-%Y%m%d-%H%M%S", local)) return 0;
        if (length > 2 && !(length == 3 && target[1] == ':')) {
            target[length - 1] = '\0';
            if (mp6_host_mkdir(target) != 0) return 0;
            target[length - 1] = '/';
        }
        for (unsigned suffix = 0; ; ++suffix) {
            const int n = suffix ? snprintf(target + length, sizeof target - length, "%s-%u.mp6perf", stamp, suffix)
                                 : snprintf(target + length, sizeof target - length, "%s.mp6perf", stamp);
            if (n < 0 || (size_t)n >= sizeof target - length) return 0;
            file = fopen(target, "wbx");
            if (file || errno != EEXIST) break;
        }
    } else {
        if (s_file && !strcmp(target, s_path)) return 1;
        /* An existing pathname can alias the active file. Never truncate it
         * while its previous stream still holds buffered records. */
        file = fopen(target, s_file ? "wbx" : "wb");
    }
    if (!file) {
        fprintf(stderr, "[MP6-PERF] cannot write %s\n", target);
        return 0;
    }
    if (s_file) mp6_perf_stop();
    s_file = file;
    memcpy(s_path, target, strlen(target) + 1);
    setvbuf(s_file, NULL, _IOFBF, 1 << 18);
    memset(s_proc, 0, sizeof(s_proc));
    s_procN = s_touchedN = s_sceneN = s_hitchId = s_hitchesUnsampled = 0;
    s_unattributedSlices = 0;
    s_procTickNs = s_selfNs = s_lastShownNs = 0;
    s_selfStart = s_lastTickNs = 0;
    s_remainingTicks = s_wantTicks;
    s_restoredScene[0] = '\0';
    s_t0 = mp6_host_monotonic_ns();
    memset(&s_ph, 0, sizeof s_ph);
    s_draws = 0;
    s_hitchesThisSecond = 0;
    s_hitchSecondNs = s_t0;
    fputs("mp6perf 3\n", s_file);
    mp6_perf_line("I platform=%s start_tick=%ld frame_budget_ns=%lld tick_budget_ns=%lld",
#if defined(__ANDROID__)
                  "android",
#elif defined(__EMSCRIPTEN__)
                  "web",
#else
                  "windows",
#endif
                  mp6_tick_count, s_budgetNs, s_tickBudgetNs);
    mp6_perf_line("B %ld 0 %lld %lld", mp6_tick_count, s_budgetNs, s_tickBudgetNs);
    /* The capture's clock origin on the host's monotonic clock, to line its
     * times up with outside records (Android: SurfaceFlinger's frame times). */
    mp6_perf_line("I t0_monotonic_ns=%llu", (unsigned long long)s_t0);
#ifdef __ANDROID__
    {
        /* Which device this is: a capture shared on its own (not packed with
         * the activity's device.txt) still says. Spaces would end a value. */
        static const char *const props[][2] = {
            {"device_maker", "ro.product.manufacturer"}, {"device_model", "ro.product.model"},
            {"device_soc", "ro.soc.model"},              {"device_platform", "ro.board.platform"},
            {"android_sdk", "ro.build.version.sdk"},
        };
        char line[512];
        int used = snprintf(line, sizeof line, "I");
        for (size_t i = 0; i < sizeof props / sizeof props[0]; ++i) {
            char value[PROP_VALUE_MAX] = "";
            if (__system_property_get(props[i][1], value) <= 0) continue;
            for (char *c = value; *c; ++c) {
                if (*c == ' ' || *c == '=') *c = '_';
            }
            const int n = snprintf(line + used, sizeof line - (size_t)used, " %s=%s", props[i][0], value);
            if (n < 0 || (size_t)n >= sizeof line - (size_t)used) break;
            used += n;
        }
        if (used > 1) mp6_perf_line("%s", line);
    }
#endif
    mp6_perf_on = 1;
    mp6_perf_renderer_capture(1);
    if (sample == NULL || sample[0] == '\0') sample = defaultSample;
    if (sample[0] >= '1' && sample[0] <= '2') {
        const int threads = sample[0] == '2' ? 7 : 1;
        s_sampling = mp6_host_sample_begin(threads) ? threads : 0;
    }
    perf_capture_stack_path();
    mp6_perf_line("I sampler=%d", s_sampling);
    perf_resolver_start();
    mp6_perf_line("I resolver=%s", s_resolver == 1 ? "thread" : "inline");
    if (s_resolver == 1) {
        mp6_host_mutex_lock(&s_resolveLock);
        s_clockT0 = s_t0;
        s_clockGen++;
        s_clockOn = 1;
        mp6_host_mutex_unlock(&s_resolveLock);
        mp6_host_sem_post(&s_resolveWake);
    }
    s_jobsDropped = 0;
    perf_scene_begin(mp6_tick_count);
    if (!s_atexit) {
        s_atexit = 1;
        mp6_at_exit(mp6_perf_stop);
    }
    fprintf(stderr, "[MP6-PERF] capturing to %s from tick %ld\n", s_path, mp6_tick_count);
    return 1;
}

void mp6_perf_stop(void)
{
    uint64_t stackEndNs = 0;
    if (s_file == NULL) return;
    if (s_stackPath[0]) {
        stackEndNs = mp6_host_monotonic_ns();
        mp6_host_sample_pause(1);
    }
    mp6_perf_renderer_capture(0);
    if (s_unattributedSlices) mp6_perf_line("I unattributed_process_slices=%lu", s_unattributedSlices);
    mp6_perf_on = 0;
    perf_scene_totals();
    perf_resolver_finish(); /* the names and reports still queued, written here */
    if (s_sampling) mp6_host_sample_pause(1);
    s_sampling = 0;
    if (s_stackPath[0]) {
        if (mp6_host_sample_export(s_stackPath, s_t0, stackEndNs)) {
            fprintf(stderr, "[MP6-PERF] saved CPU stacks to %s\n", s_stackPath);
        } else {
            fprintf(stderr, "[MP6-PERF] could not save CPU stacks to %s\n", s_stackPath);
        }
        s_stackPath[0] = '\0';
    }
    free(s_priorBudgets);
    s_priorBudgets = NULL;
    s_priorCount = s_priorCapacity = 0;
    fclose(s_file);
    s_file = NULL;
    fprintf(stderr, "[MP6-PERF] saved %s\n", s_path);
}
