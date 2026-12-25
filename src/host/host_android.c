/* Android host backend (seam contract in host.h; Windows: host_win32.c).
 *
 * The arena reservation tries the same bases in the same order as the win32
 * VirtualAlloc loop. Coroutines use the shared coro_arena.c (no fiber
 * fallback here, so -DMP6_CORO_FIBERS fails to link rather than silently
 * picking a wrong backend).
 *
 * Crashes: a SIGSEGV/SIGBUS/SIGILL/SIGFPE handler on its own sigaltstack prints
 * [MP6-CRASH], names the pc with dladdr, calls backtrace() when libc has it
 * (looked up at runtime, API 33+), then re-raises so debuggerd still writes a
 * tombstone.
 *
 * Paths resolve under MP6_HOST_BASE, which the launcher (mp6launcher.c) sets
 * before loading the game .so. As on Windows the disc root succeeds only when
 * <root>/sys/fst.bin opens. */
#include "host.h"
#include "mp6_path.h"
#include "host_file_posix.h"
#include "host_precise_sleep.h"
#include "mp6_exit.h"

#include "mp6_boot.h" /* mp6_symbolize_addr's declaration (extra exported
                       * backend symbol, same as host_win32.c) */

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <stdatomic.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000 /* kernel >= 4.17; the plain-hint
                                      * fallback below covers anything older */
#endif

/* Carved out of savestates (include/mp6_host_section.h): this file's statics
 * are the Android host's own (paths, sampler, crash state, the layout table). */
#include "mp6_host_section.h"

/* =======================================================================
 * Lifecycle: mp6_host_init
 * The win32 backend's job here is the winmm timer-resolution push for the
 * tick throttle; Linux/bionic nanosleep needs no resolution push. host.h's
 * contract for this backend: "a no-op returning nonzero". Idempotent
 * trivially.
 * ======================================================================= */
int mp6_host_init(void)
{
    return 1;
}

/* =======================================================================
 * Time
 * ======================================================================= */

uint64_t mp6_host_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void mp6_host_sleep_ns(uint64_t ns)
{
    /* Same thin-primitive contract as the win32 Sleep(ns/1e6): a 0
     * request keeps the "yield to any ready thread" semantics. */
    if (ns == 0) {
        sched_yield();
        return;
    }
    {
        struct timespec ts;
        ts.tv_sec = (time_t)(ns / 1000000000ull);
        ts.tv_nsec = (long)(ns % 1000000000ull);
        nanosleep(&ts, NULL); /* coarse by contract -- callers needing
                               * precision spin on mp6_host_monotonic_ns */
    }
}

static __thread Mp6PreciseSleep t_preciseSleep;

static void mp6_android_wait_until(int64_t targetNs)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(targetNs / 1000000000ll);
    ts.tv_nsec = (long)(targetNs % 1000000000ll);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

int mp6_host_sleep_until_ns(uint64_t deadlineNs)
{
    /* Off by default: sleeping inside the tick lets the S22+'s governor drop
     * clocks (game logic went from 3.3 to 4.9 ms a tick), so the Android
     * throttle keeps the core busy for the last ~2 ms. MP6_PRECISE_SLEEP=1
     * turns it on for A/B. */
    if (!mp6_precise_sleep_enabled(0)) return 0;
    mp6_precise_sleep(&t_preciseSleep, (int64_t)deadlineNs, mp6_android_wait_until);
    return 1;
}

void mp6_host_wallclock(Mp6DateTime *out)
{
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm); /* local, not UTC -- the GC RTC counts
                                   * the user's wall clock (host.h) */
    out->year = tm.tm_year + 1900;
    out->mon  = tm.tm_mon + 1;
    out->day  = tm.tm_mday;
    out->hour = tm.tm_hour;
    out->min  = tm.tm_min;
    out->sec  = tm.tm_sec;
    out->msec = (int)(ts.tv_nsec / 1000000);
}

/* =======================================================================
 * Memory: mp6_host_arena_reserve / mp6_host_image_below_4gb
 * ======================================================================= */

/* One fixed-base attempt that never clobbers: MAP_FIXED_NOREPLACE, or on
 * kernels before 4.17 (which ignore the flag) a plain hint whose result is
 * unmapped if it lands elsewhere. Read/write from the start like win32's
 * MEM_COMMIT; MAP_NORESERVE keeps RSS to touched pages. */
static void *mp6_try_fixed_low(uintptr_t base, size_t size)
{
    void *want = (void *)base;
    void *got = mmap(want, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == want) {
        return got;
    }
    if (got == MAP_FAILED) {
        if (errno == EEXIST) {
            return NULL; /* base occupied */
        }
        /* EINVAL/EOPNOTSUPP etc: kernel may not know the flag -- fall
         * through to the verified plain-hint attempt. */
    } else {
        /* Landed at the wrong address: old kernel treated the unknown flag
         * as a plain hint it then declined. Undo; base is unavailable. */
        munmap(got, size);
        return NULL;
    }
    got = mmap(want, size, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (got == want) {
        return got;
    }
    if (got != MAP_FAILED) {
        munmap(got, size);
    }
    return NULL;
}

void *mp6_host_arena_reserve(uintptr_t preferredBase, size_t size)
{
    /* Same candidate list, same order, same rationale as host_win32.c
     * (0x8xxxxxxx first: game/memory.c's BLOCK_CHECK_BROKEN wants the
     * high bit -- the full comment travels with the win32 copy), and the
     * same preferredBase-before-the-list precedence (host.h explains why
     * the coroutine pool names one). */
    static const uintptr_t kCandidateBases[] = {
        0x80000000u, 0x90000000u, 0xA0000000u, 0xB0000000u,
        0x40000000u, 0x50000000u, 0x60000000u, 0x70000000u, 0x20000000u, 0x30000000u,
    };
    size_t i;
    void *got = NULL;

    if (preferredBase != 0) {
        got = mp6_try_fixed_low(preferredBase, size);
        if (got && !mp6_host_range_below_4gb(got, size)) {
            munmap(got, size);
            got = NULL;
        }
    }
    for (i = 0; !got && i < sizeof(kCandidateBases) / sizeof(kCandidateBases[0]); i++) {
        got = mp6_try_fixed_low(kCandidateBases[i], size);
        if (got && mp6_host_range_below_4gb(got, size)) break;
        if (got) {
            munmap(got, size);
            got = NULL;
        }
    }
    if (!got) {
        got = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (got == MAP_FAILED) {
            return NULL; /* caller (arena.c / coro_arena.c) keeps its own FATAL policy */
        }
        if (!mp6_host_range_below_4gb(got, size)) {
            fprintf(stderr,
                    "[ERROR] mp6_host_arena_reserve: OS-picked range %p (+%zu bytes) is not "
                    "entirely below 4GB; refusing it\n",
                    got, size);
            munmap(got, size);
            return NULL;
        }
    }
    return got;
}

/* The image here is libmp6game.so -- placed low by the launcher via
 * android_dlopen_ext(ANDROID_DLEXT_RESERVED_ADDRESS). Walk the loaded
 * modules, find the one THIS function's own address lives in, and prove
 * all of its PT_LOAD segments end below 4GB. 0 on any failure to
 * identify the module -- "cannot prove the invariant", fail closed, same
 * contract as the win32 backend. */
struct Mp6ImageQuery {
    uintptr_t probe_addr;
    int found;
    int below4g;
};

static int mp6_image_phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    struct Mp6ImageQuery *q = (struct Mp6ImageQuery *)data;
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    int contains = 0;
    int i;
    (void)size;

    for (i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        uintptr_t seg_lo, seg_hi;
        if (ph->p_type != PT_LOAD) {
            continue;
        }
        seg_lo = (uintptr_t)info->dlpi_addr + (uintptr_t)ph->p_vaddr;
        seg_hi = seg_lo + (uintptr_t)ph->p_memsz;
        if (seg_lo < lo) lo = seg_lo;
        if (seg_hi > hi) hi = seg_hi;
        if (q->probe_addr >= seg_lo && q->probe_addr < seg_hi) {
            contains = 1;
        }
    }
    if (contains) {
        q->found = 1;
        q->below4g = (hi != 0 && hi <= 0x100000000ull);
        return 1; /* stop iterating */
    }
    return 0;
}

int mp6_host_image_below_4gb(void)
{
    struct Mp6ImageQuery q;
    q.probe_addr = (uintptr_t)&mp6_host_image_below_4gb;
    q.found = 0;
    q.below4g = 0;
    dl_iterate_phdr(mp6_image_phdr_cb, &q);
    return q.found && q.below4g;
}

/* Savestate ranges: the game's own statics, image-relative. The .so links SDL,
 * Aurora and libc++ statically, whose state must not be restored, so
 * tools/build.py patches in the data/bss of the port's own objects (minus the
 * mp6_host_section.h carve-out) from the link map. Unpatched, the fill pattern
 * means "no table" and restores refuse. */
#define MP6_ANDROID_STATE_RANGES_MAX 32
#define MP6_FILL4 0xA5A5A5A5u, 0xA5A5A5A5u, 0xA5A5A5A5u, 0xA5A5A5A5u
#define MP6_FILL16 MP6_FILL4, MP6_FILL4, MP6_FILL4, MP6_FILL4
__attribute__((used)) static volatile uint32_t g_stateRanges[4 + 2 * MP6_ANDROID_STATE_RANGES_MAX] = {
    0x5353364Du, 0x454C4241u, /* "M6SSABLE": the patcher's search key */
    0xA5A5A5A5u, 0xA5A5A5A5u, MP6_FILL16, MP6_FILL16, MP6_FILL16, MP6_FILL16};

int mp6_host_image_writable_sections(Mp6HostImageSection *out, int maxOut)
{
    uint32_t count = g_stateRanges[2], i;
    Dl_info info;
    if (g_stateRanges[3] != 0x7AB1E000u || count == 0 || count > MP6_ANDROID_STATE_RANGES_MAX ||
        (int)count > maxOut || !dladdr((const void *)&mp6_host_image_writable_sections, &info) ||
        info.dli_fbase == NULL) {
        return 0; /* not patched: savestates unsupported (fail closed) */
    }
    for (i = 0; i < count; i++) {
        uint32_t start = g_stateRanges[4 + 2 * i], end = g_stateRanges[5 + 2 * i];
        if (end <= start) return 0;
        snprintf(out[i].name, sizeof(out[i].name), "data%u", (unsigned)i);
        out[i].addr = (uint8_t *)info.dli_fbase + start;
        out[i].size = end - start;
    }
    return (int)count;
}

/* =======================================================================
 * Paths & filesystem
 * The launcher publishes the on-device base dir as MP6_HOST_BASE;
 * everything resolves under it. The /data/local/tmp/mp6 default matches
 * the adb smoke-test layout so the .so is usable even without the env
 * var.
 * ======================================================================= */

static const char *mp6_android_base(void)
{
    static char base[1200];
    static int init;
    static int valid;
    if (!init) {
        const char *env = getenv("MP6_HOST_BASE");
        valid = mp6_path_copy_checked(base, sizeof(base),
                                      (env && env[0]) ? env : "/data/local/tmp/mp6") == 0;
        if (!valid) {
            fprintf(stderr, "[HOST] MP6_HOST_BASE is too long -- Android host paths disabled\n");
        }
        init = 1;
    }
    return valid ? base : NULL;
}

int mp6_host_disc_root(char *buf, size_t n)
{
    /* Same contract as the win32 backend: return 0 only for a VERIFIED
     * disc root (the fst.bin openability probe), so the caller
     * (dvd_files.c) keeps its build-time -D fallback otherwise. Layout on
     * device: <base>/GP6E01/{sys/fst.bin,files/...}, mirroring the repo's
     * own orig/GP6E01 shape. */
    char candidateRoot[1200];
    char candidateFst[1200];
    const char *base = mp6_android_base();
    FILE *probe;

    if (base == NULL ||
        mp6_path_join_checked(candidateRoot, sizeof(candidateRoot), base, "GP6E01") != 0 ||
        mp6_path_join_checked(candidateFst, sizeof(candidateFst), candidateRoot,
                              "sys/fst.bin") != 0) {
        return -1;
    }

    probe = fopen(candidateFst, "rb");
    if (!probe) {
        return -1; /* not pushed to this device -- caller keeps its fallback */
    }
    fclose(probe);

    return mp6_path_copy_checked(buf, n, candidateRoot);
}

int mp6_host_save_dir(char *buf, size_t n)
{
    /* MP6_SAVE_DIR: a different memory-card folder for QA runs, so a device
     * test never touches the player's own saves. */
    const char *qa = getenv("MP6_SAVE_DIR");
    if (qa != NULL && qa[0] != '\0') return mp6_path_copy_checked(buf, n, qa);
    const char *base = mp6_android_base();
    return base ? mp6_path_join_checked(buf, n, base, "saves") : -1;
}

int mp6_host_pref_dir(char *buf, size_t n)
{
    const char *base = mp6_android_base();
    return base ? mp6_path_copy_checked(buf, n, base) : -1;
}

int mp6_host_mkdir(const char *path)
{
    struct stat st;
    if (path == NULL || path[0] == '\0') return -1;
    if (mkdir(path, 0755) != 0 && errno != EEXIST) return -1;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) return -1;
    return 0;
}

uint64_t mp6_host_process_id(void)
{
    return (uint64_t)(unsigned long)getpid();
}


int mp6_host_sync_file_path(const char *path)
{
    int fd, ok;
    if (path == NULL) return -1;
    fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    ok = fsync(fd) == 0 ? 0 : -1;
    if (close(fd) != 0) ok = -1;
    return ok;
}

int mp6_host_atomic_replace_file(const char *replacement, const char *destination)
{
    char parent[1200];
    char *slash;
    int dirfd, ok = 0;
    if (replacement == NULL || destination == NULL || destination[0] == '\0' ||
        mp6_path_copy_checked(parent, sizeof(parent), destination) != 0) return -1;
    slash = strrchr(parent, '/');
    if (slash == NULL) {
        if (mp6_path_copy_checked(parent, sizeof(parent), ".") != 0) return -1;
    } else if (slash == parent) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }
    /* POSIX rename is atomic and replaces an existing non-directory target
     * without exposing a delete-then-create window. Both savestate names are
     * sibling paths, so EXDEV is not a supported/possible success case. */
    if (rename(replacement, destination) != 0) return -1;

    /* The file itself was fsync'd before rename. Persist the directory entry
     * too, so a reported-success publish survives power loss. If this step
     * fails the rename has already happened and cannot be rolled back safely;
     * return failure honestly while leaving the atomically-published file. */
    dirfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) return -1;
    if (fsync(dirfd) != 0) ok = -1;
    if (close(dirfd) != 0) ok = -1;
    return ok;
}

/* =======================================================================
 * Coroutines -- NOT here by design: src/host/coro_arena.c (the
 * shared arena-backed minicoro backend, MCO_USE_ASM aarch64) provides
 * mp6_coro_create/switch/destroy on this platform, exactly as it does on
 * Windows. See this file's header comment.
 * ======================================================================= */

/* =======================================================================
 * Mutex / threads -- pthread equivalents of the win32 CRITICAL_SECTION /
 * CreateThread sections (msm mixer lock + opt-in leak-stress threads).
 * ======================================================================= */

/* Mp6Mutex must be able to hold a pthread_mutex_t (40 bytes on bionic
 * LP64; Mp6Mutex.opaque is 64). Same compile-time proof style as the
 * win32 backend's CRITICAL_SECTION check. */
typedef char mp6_host_mutex_size_check[
    (sizeof(pthread_mutex_t) <= sizeof(((Mp6Mutex *)0)->opaque)) ? 1 : -1];

void mp6_host_mutex_init(Mp6Mutex *m)
{
    pthread_mutex_init((pthread_mutex_t *)m->opaque, NULL);
}

void mp6_host_mutex_lock(Mp6Mutex *m)
{
    pthread_mutex_lock((pthread_mutex_t *)m->opaque);
}

void mp6_host_mutex_unlock(Mp6Mutex *m)
{
    pthread_mutex_unlock((pthread_mutex_t *)m->opaque);
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    unsigned count;
} Mp6HostSem;

typedef char mp6_host_sem_size_check[
    (sizeof(Mp6HostSem) <= sizeof(((Mp6Sem *)0)->opaque)) ? 1 : -1];

int mp6_host_sem_init(Mp6Sem *s)
{
    Mp6HostSem *h = (Mp6HostSem *)s->opaque;
    pthread_condattr_t attr;
    int ok;
    h->count = 0;
    /* Timed waits are given times on the monotonic clock (sem_wait_until). */
    if (pthread_condattr_init(&attr) != 0) return 0;
    ok = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 && pthread_mutex_init(&h->lock, NULL) == 0 &&
         pthread_cond_init(&h->ready, &attr) == 0;
    pthread_condattr_destroy(&attr);
    return ok;
}

void mp6_host_sem_post(Mp6Sem *s)
{
    Mp6HostSem *h = (Mp6HostSem *)s->opaque;
    pthread_mutex_lock(&h->lock);
    h->count++;
    pthread_cond_signal(&h->ready);
    pthread_mutex_unlock(&h->lock);
}

void mp6_host_sem_wait(Mp6Sem *s)
{
    Mp6HostSem *h = (Mp6HostSem *)s->opaque;
    pthread_mutex_lock(&h->lock);
    while (h->count == 0) pthread_cond_wait(&h->ready, &h->lock);
    h->count--;
    pthread_mutex_unlock(&h->lock);
}

int mp6_host_sem_wait_until_ns(Mp6Sem *s, uint64_t deadlineNs)
{
    Mp6HostSem *h = (Mp6HostSem *)s->opaque;
    struct timespec ts;
    int taken = 0;
    ts.tv_sec = (time_t)(deadlineNs / 1000000000ull);
    ts.tv_nsec = (long)(deadlineNs % 1000000000ull);
    pthread_mutex_lock(&h->lock);
    while (h->count == 0) {
        if (pthread_cond_timedwait(&h->ready, &h->lock, &ts) == ETIMEDOUT) break;
    }
    if (h->count != 0) {
        h->count--;
        taken = 1;
    }
    pthread_mutex_unlock(&h->lock);
    return taken;
}

int mp6_host_cpu_count(void)
{
    int n = (int)sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? n : 1;
}

typedef struct {
    void (*fn)(void *);
    void *arg;
} Mp6HostThreadThunk;

static void *mp6_host_thread_entry(void *param)
{
    Mp6HostThreadThunk t = *(Mp6HostThreadThunk *)param;
    free(param);
    t.fn(t.arg);
    return NULL;
}

int mp6_host_thread_start(void (*fn)(void *), void *arg);

void mp6_host_thread_frame_priority(void)
{
    /* The display thread's level (android.os.Process.THREAD_PRIORITY_DISPLAY):
     * above ordinary work, so the scheduler keeps it on the fast cores. A
     * refusal leaves the thread as it was. */
    (void)setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -4);
}

/* ---- The display's refresh clock (mp6_host_display_vsync_ns) ----
 * A thread of its own with a looper takes the compositor's frame callback and
 * keeps the time of the last one. It asks for the next callback only while
 * somebody has read the clock in the last half second, so an idle or
 * backgrounded game is not woken 120 times a second for nothing.
 * libandroid's functions are looked up by name: one of them is newer than
 * the oldest Android this builds for. */
typedef void (*Mp6FrameCallback)(long frameTimeNanos, void *data);
static void *(*s_vsGetInstance)(void);
static void (*s_vsPost)(void *choreographer, Mp6FrameCallback callback, void *data);
static void *(*s_vsLooperPrepare)(int opts);
static int (*s_vsLooperPoll)(int timeoutMillis, int *outFd, int *outEvents, void **outData);
static void *s_vsChoreographer;
static _Atomic int64_t s_vsLastNs, s_vsReadNs;
static _Atomic int s_vsPosted;

static void mp6_vsync_callback(long frameTimeNanos, void *data)
{
    (void)data;
    atomic_store(&s_vsLastNs, (int64_t)frameTimeNanos);
    if ((int64_t)mp6_host_monotonic_ns() - atomic_load(&s_vsReadNs) < 500000000ll) {
        s_vsPost(s_vsChoreographer, mp6_vsync_callback, NULL);
    } else {
        atomic_store(&s_vsPosted, 0);
    }
}

static void mp6_vsync_thread(void *unused)
{
    void *lib = dlopen("libandroid.so", RTLD_NOW);
    (void)unused;
    if (lib == NULL) return;
    s_vsGetInstance = (void *(*)(void))dlsym(lib, "AChoreographer_getInstance");
    s_vsPost = (void (*)(void *, Mp6FrameCallback, void *))dlsym(lib, "AChoreographer_postFrameCallback");
    s_vsLooperPrepare = (void *(*)(int))dlsym(lib, "ALooper_prepare");
    s_vsLooperPoll = (int (*)(int, int *, int *, void **))dlsym(lib, "ALooper_pollOnce");
    if (!s_vsGetInstance || !s_vsPost || !s_vsLooperPrepare || !s_vsLooperPoll) return;
    if (s_vsLooperPrepare(0) == NULL) return;
    s_vsChoreographer = s_vsGetInstance();
    if (s_vsChoreographer == NULL) return;
    for (;;) {
        if (!atomic_load(&s_vsPosted) &&
            (int64_t)mp6_host_monotonic_ns() - atomic_load(&s_vsReadNs) < 500000000ll) {
            atomic_store(&s_vsPosted, 1);
            s_vsPost(s_vsChoreographer, mp6_vsync_callback, NULL);
        }
        (void)s_vsLooperPoll(100, NULL, NULL, NULL);
    }
}

int64_t mp6_host_display_vsync_ns(void)
{
    static _Atomic int s_started;
    int expected = 0;
    atomic_store(&s_vsReadNs, (int64_t)mp6_host_monotonic_ns());
    if (atomic_compare_exchange_strong(&s_started, &expected, 1)) {
        if (mp6_host_thread_start(mp6_vsync_thread, NULL) != 0) return 0;
    }
    return atomic_load(&s_vsLastNs);
}

void mp6_host_thread_name(const char *name)
{
    pthread_setname_np(pthread_self(), name);
}

int mp6_host_thread_start(void (*fn)(void *), void *arg)
{
    Mp6HostThreadThunk *t = (Mp6HostThreadThunk *)malloc(sizeof(*t));
    pthread_t th;
    int err;
    if (!t) {
        return ENOMEM;
    }
    t->fn = fn;
    t->arg = arg;
    err = pthread_create(&th, NULL, mp6_host_thread_entry, t);
    if (err != 0) {
        free(t);
        return err; /* callers include this code in their failure print */
    }
    /* Detached lifetime, mirroring the win32 backend's never-closed HANDLE
     * (these opt-in stress threads run for the life of the process). */
    pthread_detach(th);
    return 0;
}

/* =======================================================================
 * Read-only content files (host_file_posix.h)
 * ======================================================================= */

struct Mp6HostFile {
    int fd;
};

Mp6HostFile *mp6_host_file_open(const char *utf8Path)
{
    Mp6HostFile *f;
    int fd = mp6_posix_file_open(utf8Path);
    if (fd < 0) return NULL;
    f = (Mp6HostFile *)malloc(sizeof(*f));
    if (f == NULL) {
        close(fd);
        return NULL;
    }
    f->fd = fd;
    return f;
}

int64_t mp6_host_file_size(Mp6HostFile *f)
{
    return f != NULL ? mp6_posix_file_size(f->fd) : -1;
}

int64_t mp6_host_file_read_at(Mp6HostFile *f, void *dst, size_t len, uint64_t offset)
{
    return f != NULL ? mp6_posix_file_read_at(f->fd, dst, len, offset) : -1;
}

void mp6_host_file_close(Mp6HostFile *f)
{
    if (f == NULL) return;
    close(f->fd);
    free(f);
}

int mp6_host_file_prefetch(const char *utf8Path, uint64_t offset, uint64_t len)
{
    (void)utf8Path;
    (void)offset;
    (void)len;
    return 0; /* app storage: the kernel page cache already reads ahead */
}




void mp6_host_crash_install(void)
{
    /* Let Android handle fatal signals without a private signal stack. */
}

/* ---------------------------------------------------------------------
 * mp6_symbolize_addr (mp6_boot.h): names an address with dladdr; every extern
 * function in libmp6game.so is a dynamic symbol. Used by malloc_direct.c's
 * alloc census.
 * --------------------------------------------------------------------- */
void mp6_symbolize_addr(void *addr, char *outBuf, size_t outBufSz)
{
    Dl_info di;
    if (outBufSz == 0) {
        return;
    }
    outBuf[0] = '\0';
    if (addr && dladdr(addr, &di) && di.dli_sname) {
        snprintf(outBuf, outBufSz, "%s+0x%llx", di.dli_sname,
                 (unsigned long long)((uintptr_t)addr - (uintptr_t)di.dli_saddr));
    } else {
        snprintf(outBuf, outBufSz, "<no symbol for %p>", addr);
    }
}

/* =======================================================================
 * The port's exit work (include/mp6_exit.h): the Android clean shutdown
 * runs it and then _exit()s, so the vendor graphics libraries are never
 * destroyed under the platform's UI render thread.
 * ======================================================================= */
#define MP6_EXIT_WORK_MAX 32
static void (*s_exitWork[MP6_EXIT_WORK_MAX])(void);
static int s_exitWorkCount;
static pthread_mutex_t s_exitWorkLock = PTHREAD_MUTEX_INITIALIZER;

int mp6_at_exit(void (*fn)(void))
{
    pthread_mutex_lock(&s_exitWorkLock);
    if (s_exitWorkCount < MP6_EXIT_WORK_MAX) s_exitWork[s_exitWorkCount++] = fn;
    pthread_mutex_unlock(&s_exitWorkLock);
    return atexit(fn); /* any other exit() path still runs it */
}

void mp6_exit_work_run(void)
{
    for (;;) {
        void (*fn)(void) = NULL;
        pthread_mutex_lock(&s_exitWorkLock);
        if (s_exitWorkCount > 0) fn = s_exitWork[--s_exitWorkCount];
        pthread_mutex_unlock(&s_exitWorkLock);
        if (!fn) break;
        fn();
    }
}
