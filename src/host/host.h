/* The OS seam: every OS-facing mechanism behind one small interface, so a
 * platform is one backend file (host_win32.c in both builds, host_android.c,
 * host_emscripten.c). SDL-free, since headless links no SDL; things SDL already
 * covers (audio, window, input) aren't here. Depends only on stdint/stddef,
 * because both the decomp and Aurora compile flavours include it. */
#ifndef MP6_HOST_H
#define MP6_HOST_H

#include <stddef.h>
#include <stdint.h>

/* Every game-visible pointer is narrowed through u32 somewhere in the
 * original ABI.  Use an exclusive 4-GB end so a one-byte range beginning at
 * 0xffffffff is valid while any byte at 0x100000000 is rejected. */
static inline int mp6_host_range_below_4gb(const void *base, size_t size)
{
    uint64_t lo;
    if (base == NULL) return 0;
    lo = (uint64_t)(uintptr_t)base;
    return lo < 0x100000000ull && (uint64_t)size <= 0x100000000ull - lo;
}

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------
 * Opaque/plain types
 * --------------------------------------------------------------------- */

/* A stackful coroutine context (one per HuPrc process). Opaque; created/
 * destroyed only via mp6_coro_create/mp6_coro_destroy below. */
typedef struct Mp6Coro Mp6Coro;

/* A plain (non-recursive) mutex with caller-provided static storage, so a
 * backend needs no allocation for it. Sized to hold any backend's native
 * object (win32 CRITICAL_SECTION is 40 bytes on x64; host_win32.c
 * static-asserts the fit). Zero-initialized storage is NOT a valid mutex
 * -- call mp6_host_mutex_init exactly once first. */
typedef struct Mp6Mutex {
    void *opaque[8];
} Mp6Mutex;

/* A counting semaphore with caller-provided storage, for worker threads
 * that sleep until there is work (mp6_host_sem_* below). Same rules as
 * Mp6Mutex: call mp6_host_sem_init exactly once first. */
typedef struct Mp6Sem {
    void *opaque[24];
} Mp6Sem;

/* Local wall-clock ("RTC") calendar time. Fields mirror what the one
 * consumer (shims_manual.c's OSGetTime/OSGetTick RTC seed) needs: local
 * time, no zone info, msec 0-999, mon 1-12, day 1-31, year AD
 * (e.g. 2026). */
typedef struct Mp6DateTime {
    int year;
    int mon;
    int day;
    int hour;
    int min;
    int sec;
    int msec;
} Mp6DateTime;

/* ---------------------------------------------------------------------
 * Lifecycle (2)
 * --------------------------------------------------------------------- */

/* Raise the OS timer resolution for the process (win32: timeBeginPeriod(1)
 * via LoadLibrary, undone atexit). Idempotent; nonzero when it took effect.
 * Only the tick throttle calls it, when pacing engages (MP6_TICK_HZ=0 must
 * load no winmm). Android: a no-op returning nonzero. */
int mp6_host_init(void);

/* Installs the host's crash reporting: win32 = a dbghelp
 * SetUnhandledExceptionFilter handler with a symbolized stack walk. Call
 * once, as early as possible in main() -- both main_native.c mains do.
 * Android: honest no-op (debuggerd tombstones already exist); the seam
 * call exists so an upgrade there is additive. */
void mp6_host_crash_install(void);

#ifdef _WIN32
/* GUI releases have no console. Preserve explicitly redirected output (tests
 * and command-line diagnostics); otherwise log next to the working saves,
 * keeping the preceding session for crash investigation. */
void mp6_host_release_logging_init(void);
#endif

/* ---------------------------------------------------------------------
 * Time (3)
 * --------------------------------------------------------------------- */

/* Monotonic time in nanoseconds since an arbitrary process-stable epoch.
 * win32: QueryPerformanceCounter scaled to ns with exact integer math
 * (sec + remainder split; no double rounding, monotone). android:
 * clock_gettime(CLOCK_MONOTONIC). Consumers: the tick throttle's
 * absolute-deadline math and OSGetTime/OSGetTick's RTC-seeded timebase --
 * both keep their own deadline/seed math and treat this as the raw
 * counter it is (1 ns units, timebase constant 1000000000 per second). */
uint64_t mp6_host_monotonic_ns(void);

/* Coarse OS sleep -- a thin primitive, NOT a precise waiter. win32:
 * Sleep(ns / 1000000), so sub-millisecond values (including 0) are
 * Sleep(0) = "yield to any ready thread" -- semantics the tick throttle's
 * 2..3ms band relies on. Callers needing precision keep their own spin on
 * mp6_host_monotonic_ns (the tick throttle does). android: nanosleep with
 * the same "coarse is fine" contract. */
void mp6_host_sleep_ns(uint64_t ns);

/* Sleep until just before an absolute monotonic deadline, aiming early by the
 * timer's measured lateness (host_precise_sleep.h), so the caller spins only a
 * short tail. 1 = handled, 0 = not available here (keep the coarse sleep and
 * spin). win32: waitable timer, on by default; Android: clock_nanosleep, off
 * by default (sleeping lets the S22+ governor drop clocks); web: none.
 * MP6_PRECISE_SLEEP=0|1 overrides. */
int mp6_host_sleep_until_ns(uint64_t deadlineNs);

/* Local wall-clock calendar time, for the one RTC-seed consumer
 * (OSGetTime's "ticks since 2000-01-01 local" base). win32: GetLocalTime.
 * android: localtime_r. Local -- not UTC -- deliberately: the GC RTC
 * counts the user's wall-clock time (see shims_manual.c's RTC comment,
 * which travels with the call site). */
void mp6_host_wallclock(Mp6DateTime *out);

/* ---------------------------------------------------------------------
 * Memory
 * --------------------------------------------------------------------- */

#ifdef _WIN32
/* Reserve address space for the largest game arena and coroutine pool before
 * graphics/launcher allocations can fragment the low 4 GB. No heap setting is
 * latched and no pages committed here. Idempotent; zero means reservation failed. */
int mp6_host_memory_prepare(void);
/* Preserve the whole range for saved stack addresses. Commit each slot
 * on creation or before restoring a verified quick-save into it. */
void *mp6_host_win32_coro_pool(void);
void *mp6_host_win32_coro_slot(int slot);
/* The unused final heap keeps its address range and its root block.
 * Give its backing back to Windows until a caller needs that heap. */
void mp6_host_win32_defer_space(void *heap, size_t bytes);
size_t mp6_host_win32_deferred_space(void);
int mp6_host_win32_commit_space(void);
#endif

/* Reserve and commit a game-visible region at the low candidate bases
 * (0x80000000 first, for game/memory.c's high-bit check); an OS-chosen address
 * is accepted only if the whole region is below 4 GB. NULL on failure; callers
 * own the fatal policy. preferredBase (0 = none) is tried first: the arena's
 * size is now a setting, and with first-fit that moved the coroutine pool,
 * whose saved stack pointers a savestate can't relocate. */
void *mp6_host_arena_reserve(uintptr_t preferredBase, size_t size);

/* Nonzero if the game image (code and statics) is entirely below 4 GB, which
 * u32 <-> pointer round-trips rely on. 0 on query failure too, so the boot
 * assert in main_native.c fails closed. */
int mp6_host_image_below_4gb(void);

/* One writable PE/ELF section of the running image, as reported by
 * mp6_host_image_writable_sections(). `name` is NUL-terminated (PE section
 * names are 8 raw bytes and are NOT NUL-terminated when exactly 8 chars
 * long, so the 9th byte here exists purely to guarantee termination). */
typedef struct {
    char   name[9];
    void  *addr;
    size_t size;
} Mp6HostImageSection;

/* Savestate support: fills `out` with this image's writable sections (the
 * game's own globals/BSS, which live in the binary's fixed non-ASLR data
 * segments, not in the game arena) and returns how many entries were
 * written -- 0 on any query failure, so callers fail closed exactly like
 * mp6_host_image_below_4gb above. Reports every writable section including
 * the host-owned carve-out; excluding that one is the savestate module's
 * own policy decision (include/mp6_savestate.h). */
int mp6_host_image_writable_sections(Mp6HostImageSection *out, int maxOut);

/* Coroutine-pool introspection for savestates (src/host/coro_arena.c).
 * Suspended HuPrc coroutines are the one place this port holds genuinely
 * resumable execution state, and their stacks live in this pool rather than
 * in the game arena, so a savestate must capture them explicitly. Slots are
 * captured whole -- see coro_arena.c's own comment for why a measured
 * high-water mark is deliberately not used. */
void  *mp6_coro_pool_base(void);
size_t mp6_coro_pool_size(void);
size_t mp6_coro_slot_size(void);
int    mp6_coro_slot_count(void);
int    mp6_coro_slot_in_use(int slot);
void  *mp6_coro_slot_addr(int slot);
/* Peak concurrent slots since boot. Already tracked by the arena backend for
 * its MP6_CORO_DEBUG exit line; exported so a live memory panel can show it
 * without arming that lever and without waiting for exit. The fiber backend
 * has no pool, and reports 0 for the same reason it reports an empty pool. */
int    mp6_coro_slots_peak(void);
/* Savestate hooks around the coroutine backend's host runtime state: called
 * before a capture snapshots memory and right after a restore commits it.
 * The web build records and re-applies asyncify's resume ids there
 * (coro_arena.c); elsewhere both do nothing. Rehydrate returns 0 on
 * success. */
void   mp6_coro_savestate_precapture(void);
int    mp6_coro_savestate_rehydrate(void);
/* Web dev builds: the startup block holding the first coroutine slots
 * (host_emscripten.c), or NULL; and a slot's memory, allocated on first use
 * (NULL when out of memory). */
void  *mp6_host_web_coro_pool(void);
void  *mp6_host_web_coro_slot(int slot);
/* Coroutine handles restore as raw pointers because the wrapper array is a
 * pinned static; moving them to the heap would need index serialization. */

/* ---------------------------------------------------------------------
 * Paths & filesystem (4)
 *
 * The _dir/_root functions return 0 with a NUL-terminated path in buf, or
 * nonzero and the caller keeps its fallback. Paths may be relative.
 * --------------------------------------------------------------------- */

/* The extracted disc tree's root ("<...>/GP6E01" -- the directory holding
 * sys/fst.bin and files/), VERIFIED to exist: this returns 0 only after
 * probing "<root>/sys/fst.bin" openable. win32: an exe-relative walk to
 * the sibling decomp checkout's extracted disc (this repo's fixed
 * layout); the caller (dvd_files.c) appends "/files" and "/sys/fst.bin"
 * and keeps its build-time -D fallback when this returns nonzero.
 * android: shell-provided app storage root (MP6_HOST_BASE). */
int mp6_host_disc_root(char *buf, size_t n);

/* Base directory for memory-card (GCI-folder) storage. win32: the
 * cwd-relative "saves" -- deliberately NOT "<exe>/saves": existing save
 * layouts are cwd-relative, and changing the resolution would orphan
 * them. android: "<app files dir>/saves". */
int mp6_host_save_dir(char *buf, size_t n);

/* Base directory for the port's own cache files (the decode-ahead index and
 * the disc prefetch list). win32: "." -- the cwd. */
int mp6_host_pref_dir(char *buf, size_t n);

/* Create a directory (parents NOT created; mirrors CreateDirectoryW /
 * mkdir(2)). Returns 0 only when the resulting target is a real directory;
 * an existing file, symlink/reparse point, or any other failure is rejected. */
int mp6_host_mkdir(const char *path);

/* Stable for this process lifetime and distinct between concurrently-running
 * game instances. Used only to isolate sibling temporary save files. */
uint64_t mp6_host_process_id(void);

/* Force a completely closed file's data/metadata through the host storage
 * cache before it is atomically published. Returns 0 only after the host's
 * durability primitive succeeds. */
int mp6_host_sync_file_path(const char *path);

/* Atomically publish a completely-written sibling temporary file over a
 * destination. `replacement` and `destination` must be on the same volume.
 * Success removes/replaces `replacement`; failure leaves the existing
 * destination untouched whenever the host API can provide that guarantee.
 * POSIX also fsyncs the parent directory after rename. If that post-rename
 * durability sync fails, -1 is returned even though the new file is already
 * atomically visible (rolling it back would be less safe). */
int mp6_host_atomic_replace_file(const char *replacement, const char *destination);

/* ---------------------------------------------------------------------
 * Coroutines (3): the HuPrc scheduler's context backend. Default is minicoro
 * on stacks from the low arena (coro_arena.c); -DMP6_CORO_FIBERS selects
 * win32 fibers.
 * --------------------------------------------------------------------- */

/* A suspended coroutine running fn(arg) when first switched to. stack and
 * stack_size are caller storage (the fiber backend ignores stack). fn never
 * returns: processes end via HuPrcEnd, and the trampoline fails loudly if one
 * returns. win32 exits on creation failure instead of returning NULL. */
Mp6Coro *mp6_coro_create(void (*fn)(void *), void *arg, void *stack, size_t stack_size);

/* The one switch primitive: mp6_coro_switch(c) runs c from the dispatcher
 * (nesting restores the previous dispatcher); mp6_coro_switch(NULL) yields
 * back to it. Game thread only. */
void mp6_coro_switch(Mp6Coro *to);

/* Destroy a SUSPENDED coroutine (never the one currently running -- same
 * rule as win32 DeleteFiber; both call sites run on the dispatcher
 * context). Frees the context and, in the fiber backend, its OS-managed
 * stack. */
void mp6_coro_destroy(Mp6Coro *c);

/* ---------------------------------------------------------------------
 * Mutex / threads (4) -- msm mixer lock + opt-in leak-stress threads
 * --------------------------------------------------------------------- */

/* Initialize m's storage as a mutex. Call exactly once per mutex before
 * any lock/unlock (msm_bridge.c guards with its own init flag). There is
 * deliberately no destroy: both existing mutexes are process-lifetime.
 * win32: InitializeCriticalSection. android: pthread_mutex_init. */
void mp6_host_mutex_init(Mp6Mutex *m);
/* Blocking lock. Same-thread recursion is NOT part of the contract even
 * though win32 CRITICAL_SECTION happens to allow it -- no current caller
 * recurses (the msm mixer/group locks are leaf locks). */
void mp6_host_mutex_lock(Mp6Mutex *m);
void mp6_host_mutex_unlock(Mp6Mutex *m);

/* Start a process-lifetime background thread (decode-ahead, disc prefetch and
 * savestate workers, the audio leak-test hooks). Returns 0 or an OS error
 * code. win32 never closes the handle; leakgate.py samples the handle count,
 * which stays stable. */
int mp6_host_thread_start(void (*fn)(void *), void *arg);
/* Names the calling thread for profilers (Android: what /proc, simpleperf and
 * Perfetto show; every game thread was "SDLThread"). At most 15 characters.
 * Elsewhere a no-op. */
void mp6_host_thread_name(const char *name);
/* The calling thread builds frames: keep it on fast cores at full clock. */
void mp6_host_thread_frame_priority(void);
/* When the display last started a refresh, on the mp6_host_monotonic_ns
 * clock. 0 where the platform does not say (the caller then keeps a grid of
 * its own). Android: the compositor's frame callback. */
int64_t mp6_host_display_vsync_ns(void);

/* Counting semaphore for background workers (src/os/decode_ahead.c).
 * Returns 0 from init when the platform has no threads (the web build),
 * and callers then do the work on the calling thread instead. post adds
 * one count; wait blocks until a count is available and takes it. */
int mp6_host_sem_init(Mp6Sem *s);
void mp6_host_sem_post(Mp6Sem *s);
void mp6_host_sem_wait(Mp6Sem *s);
/* Wait for a post until an absolute mp6_host_monotonic_ns time: 1 = taken,
 * 0 = the time came first. The thread sleeps in the system for all of it. */
int mp6_host_sem_wait_until_ns(Mp6Sem *s, uint64_t deadlineNs);

/* Logical CPUs this process may run on (its affinity mask), at least 1. */
int mp6_host_cpu_count(void);

/* ---------------------------------------------------------------------
 * Read-only content files (5) -- the disc layer (src/dvd/dvd_files.c)
 * --------------------------------------------------------------------- */

/* An open read-only file. Reads are positional, so one handle serves any
 * number of readers and needs no seek state; the disc layer keeps one open
 * per disc file instead of reopening it for every DVDOpen.
 * win32: CreateFileW + ReadFile at an OVERLAPPED offset. android: open +
 * pread. web: the page's content provider (src/web/web_content.c) for
 * paths it serves, else open + pread. */
typedef struct Mp6HostFile Mp6HostFile;

/* NULL when the file cannot be opened. utf8Path is an operational path. */
Mp6HostFile *mp6_host_file_open(const char *utf8Path);
/* Size in bytes, or -1. */
int64_t mp6_host_file_size(Mp6HostFile *f);
/* Reads up to len bytes at offset into dst; returns the count read (short
 * only at end of file) or -1 on error. */
int64_t mp6_host_file_read_at(Mp6HostFile *f, void *dst, size_t len, uint64_t offset);
void mp6_host_file_close(Mp6HostFile *f);
/* Starts fetching [offset, offset+len) of utf8Path ahead of the reads that
 * will want it, without waiting. Returns 1 when the host acted on it -- the
 * web build, where every read is a round trip to the page's content
 * provider -- and 0 where reads are local and nothing is gained (win32,
 * android). With a NULL path, only answers whether the host prefetches. */
int mp6_host_file_prefetch(const char *utf8Path, uint64_t offset, uint64_t len);

/* ---------------------------------------------------------------------
 * Diagnostics (1)
 * --------------------------------------------------------------------- */

/* Current resident-set ("working set") size in bytes; 0 when the host
 * cannot sample it (callers fail open -- the RSS watchdog stays silent
 * rather than false-firing). win32: GetProcessMemoryInfo WorkingSetSize.
 * android: /proc/self/statm. Growth-gated only; never threshold-compared
 * across platforms. */
size_t mp6_host_rss_bytes(void);

#ifdef __cplusplus
}
#endif

#endif /* MP6_HOST_H */
