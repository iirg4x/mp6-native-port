/* Windows host backend (contract in host.h), both builds; links kernel32,
 * dbghelp and psapi. The only file under src/ that includes windows.h, apart
 * from aurora_bridge.c's console placement. */
#include "mp6_build.h"
#include "host.h"
#include "mp6_path.h"
#include "mp6_utf8_file.h"
#include "mp6_heap_scale.h"
#include "mp6_savestate.h"
#include "mp6_coro_layout.h"
#include "host_precise_sleep.h"
#include "mp6_perf.h" /* the sampler it reports through */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h> /* DWM_TIMING_INFO (the refresh clock) */
#include <limits.h>
#if MP6_INPUT_SCRIPTS
#include <dbghelp.h>
#endif
#include <psapi.h> /* GetModuleInformation for the low-address image check */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mp6_boot.h" /* mp6_symbolize_addr's own declaration (crash section below) */

/* Savestate carve-out; after this TU's headers (see mp6_host_section.h). */
#include "mp6_host_section.h"

#if MP6_INPUT_SCRIPTS
#pragma comment(lib, "dbghelp.lib")

/* Developer GUI logging. Keep this independent of the game arena, renderer and
 * configuration so early startup failures and crash-handler stderr are saved.
 * Inherited pipes/files belong to the caller and must never be redirected.
 * Debug/headless entry points do not call this function. */
static int mp6_host_output_redirected(DWORD channel)
{
    HANDLE handle = GetStdHandle(channel);
    DWORD type;
    if (handle == NULL || handle == INVALID_HANDLE_VALUE) return 0;
    type = GetFileType(handle);
    return type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE;
}

void mp6_host_release_logging_init(void)
{
    int keepOut = mp6_host_output_redirected(STD_OUTPUT_HANDLE);
    int keepErr = mp6_host_output_redirected(STD_ERROR_HANDLE);
    wchar_t directory[MP6_WINDOWS_PATH_WCHARS];
    wchar_t latest[MP6_WINDOWS_PATH_WCHARS];
    wchar_t previous[MP6_WINDOWS_PATH_WCHARS];
    DWORD error;
    if (keepOut && keepErr) return;
    if (mp6_utf8_to_wide_full_path("logs", directory, MP6_WINDOWS_PATH_WCHARS) != 0 ||
        mp6_utf8_to_wide_full_path("logs/mp6.log", latest, MP6_WINDOWS_PATH_WCHARS) != 0 ||
        mp6_utf8_to_wide_full_path("logs/mp6.previous.log", previous, MP6_WINDOWS_PATH_WCHARS) != 0) return;
    if (!CreateDirectoryW(directory, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return;
    if (!MoveFileExW(latest, previous, MOVEFILE_REPLACE_EXISTING)) {
        error = GetLastError();
        /* A concurrent game may still own this log. Do not truncate it. */
        if (error != ERROR_FILE_NOT_FOUND) return;
    }
    /* Append handles keep stdout and stderr from overwriting each other's
     * writes. freopen initializes the CRT FILE objects even when the GUI
     * subsystem started with invalid standard descriptors. */
    if (!keepOut) _wfreopen(latest, L"a", stdout);
    if (!keepErr) _wfreopen(latest, L"a", stderr);
    setvbuf(stderr, NULL, _IONBF, 0);
}
#endif /* MP6_INPUT_SCRIPTS */

/* =======================================================================
 * mp6_host_init: timeBeginPeriod(1) for the throttle's sleeps, loaded from
 * winmm.dll at runtime (not linked; coarser sleeps if it's missing). The
 * resolution stays raised for the process; atexit restores it. */

typedef UINT (WINAPI *MP6TimePeriodFn)(UINT); /* timeBeginPeriod/timeEndPeriod shape (MMRESULT == UINT) */
static MP6TimePeriodFn g_timeEndPeriodFn = NULL;
static bool            g_timePeriodRaised = false;

static void mp6_host_timer_res_atexit(void)
{
    if (g_timePeriodRaised && g_timeEndPeriodFn) {
        g_timeEndPeriodFn(1);
        g_timePeriodRaised = false;
    }
}

int mp6_host_init(void)
{
    static int s_done = 0;
    if (s_done) {
        return g_timePeriodRaised ? 1 : 0; /* idempotent -- first call's result */
    }
    s_done = 1;
    {
        HMODULE winmm = LoadLibraryA("winmm.dll");
        if (winmm) {
            MP6TimePeriodFn beginFn = (MP6TimePeriodFn)(void *)GetProcAddress(winmm, "timeBeginPeriod");
            g_timeEndPeriodFn = (MP6TimePeriodFn)(void *)GetProcAddress(winmm, "timeEndPeriod");
            if (beginFn && beginFn(1) == 0 /* TIMERR_NOERROR */) {
                g_timePeriodRaised = true;
                atexit(mp6_host_timer_res_atexit);
            }
        }
    }
    return g_timePeriodRaised ? 1 : 0;
}

/* =======================================================================
 * Time: mp6_host_monotonic_ns / mp6_host_sleep_ns / mp6_host_wallclock
 * QPC/Sleep/GetLocalTime -- the primitives behind aurora_bridge.c's tick
 * throttle and shims_manual.c's OSGetTime timebase. The QPC->ns scaling
 * is exact integer math (seconds + remainder split), so the result is
 * monotone and free of double-rounding artifacts; consumers scale from ns
 * with a fixed 1e9 timebase instead of the machine's QPC frequency.
 * ======================================================================= */

uint64_t mp6_host_monotonic_ns(void)
{
    static LARGE_INTEGER s_freq;
    static int s_freqInit;
    LARGE_INTEGER now;
    if (!s_freqInit) {
        QueryPerformanceFrequency(&s_freq); /* cannot fail on XP+ */
        s_freqInit = 1;
    }
    QueryPerformanceCounter(&now);
    {
        uint64_t c = (uint64_t)now.QuadPart;
        uint64_t f = (uint64_t)s_freq.QuadPart;
        /* (c%f) < f <= a few GHz, so (c%f)*1e9 fits u64 comfortably. */
        return (c / f) * 1000000000ull + (c % f) * 1000000000ull / f;
    }
}

void mp6_host_sleep_ns(uint64_t ns)
{
    /* Thin primitive by contract (host.h): sub-ms (including 0) becomes
     * Sleep(0) -- "yield to any ready thread". */
    Sleep((DWORD)(ns / 1000000ull));
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

/* The tick throttle's thread owns this timer; a high-resolution waitable
 * timer (Windows 10 1803+) wakes within about half a millisecond without
 * timeBeginPeriod. NULL until first use, INVALID_HANDLE_VALUE when the
 * system has none. */
static _Thread_local HANDLE t_preciseTimer;
static _Thread_local Mp6PreciseSleep t_preciseSleep;

static void mp6_win32_wait_until(int64_t targetNs)
{
    LARGE_INTEGER due;
    int64_t wait = targetNs - (int64_t)mp6_host_monotonic_ns();
    if (wait <= 0) return;
    due.QuadPart = -(wait / 100); /* relative, in 100 ns units */
    if (SetWaitableTimerEx(t_preciseTimer, &due, 0, NULL, NULL, NULL, 0)) {
        WaitForSingleObject(t_preciseTimer, INFINITE);
    }
}

int mp6_host_sleep_until_ns(uint64_t deadlineNs)
{
    if (!mp6_precise_sleep_enabled(1)) return 0;
    if (t_preciseTimer == NULL) {
        t_preciseTimer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                TIMER_ALL_ACCESS);
        if (t_preciseTimer == NULL) t_preciseTimer = INVALID_HANDLE_VALUE;
    }
    if (t_preciseTimer == INVALID_HANDLE_VALUE) return 0;
    mp6_precise_sleep(&t_preciseSleep, (int64_t)deadlineNs, mp6_win32_wait_until);
    return 1;
}

void mp6_host_wallclock(Mp6DateTime *out)
{
    SYSTEMTIME lt;
    GetLocalTime(&lt);
    out->year = lt.wYear;
    out->mon  = lt.wMonth;
    out->day  = lt.wDay;
    out->hour = lt.wHour;
    out->min  = lt.wMinute;
    out->sec  = lt.wSecond;
    out->msec = lt.wMilliseconds;
}

/* Low-memory reservations for the game arena (src/os/arena.c) and the
 * coroutine pool (coro_arena.c). Reserve both before graphics start.
 * Commit the selected game heap at Play and coroutine stacks on use. */

static void *g_preparedGameArena;
static void *g_preparedCoroPool;
static unsigned char *g_gameArenaEnd;
static _Atomic size_t g_deferredSpace;

/* Called after HuMem has initialized the last, entirely free heap.
 * Its single circular-list header stays readable even when it lies just
 * before a block boundary. Only entire, aligned savestate blocks at the
 * very end of this run's arena may become implicit zeros. */
void mp6_host_win32_defer_space(void *heap, size_t bytes)
{
    const size_t block = MP6_SAVESTATE_BLOCK_BYTES;
    if (!g_gameArenaEnd || !heap || g_deferredSpace || bytes < 2 * block ||
        (uintptr_t)heap < (uintptr_t)g_preparedGameArena ||
        (unsigned char *)heap + bytes != g_gameArenaEnd ||
        (size_t)(g_gameArenaEnd - (unsigned char *)g_preparedGameArena) % block) return;
    size_t unused = (bytes / block - 1) * block;
    if (VirtualFree(g_gameArenaEnd - unused, unused, MEM_DECOMMIT))
        g_deferredSpace = unused;
}

size_t mp6_host_win32_deferred_space(void) { return g_deferredSpace; }

int mp6_host_win32_commit_space(void)
{
    const size_t bytes = g_deferredSpace;
    if (bytes) {
        void *start = g_gameArenaEnd - bytes;
        if (VirtualAlloc(start, bytes, MEM_COMMIT, PAGE_READWRITE) != start)
            return 0;
        g_deferredSpace = 0;
    }
    return 1;
}

static void *mp6_find_low_region(uintptr_t preferredBase, size_t size, DWORD allocationType)
{
    /* 0x8xxxxxxx first, like MEM1: game/memory.c treats a block pointer without
         * the high bit as a broken chain. Lower bases are a fallback. */
    static const uintptr_t kCandidateBases[] = {
        0x80000000u, 0x90000000u, 0xA0000000u, 0xB0000000u,
        0x40000000u, 0x50000000u, 0x60000000u, 0x70000000u, 0x20000000u, 0x30000000u,
    };
    size_t i;
    void *got = NULL;
    if (size == 0 || (uint64_t)size > 0xFFFF0000ull) return NULL;

    if (preferredBase != 0) {
        got = VirtualAlloc((void *)preferredBase, size, allocationType, PAGE_READWRITE);
        if (got && !mp6_host_range_below_4gb(got, size)) {
            VirtualFree(got, 0, MEM_RELEASE);
            got = NULL;
        }
    }
    for (i = 0; !got && i < sizeof(kCandidateBases) / sizeof(kCandidateBases[0]); i++) {
        void *want = (void *)kCandidateBases[i];
        got = VirtualAlloc(want, size, allocationType, PAGE_READWRITE);
        if (got && mp6_host_range_below_4gb(got, size)) break;
        if (got) {
            VirtualFree(got, 0, MEM_RELEASE);
            got = NULL;
        }
    }
    /* A sparse list of fixed addresses can miss large free holes between
     * driver allocations. Walk actual free regions, high-bit addresses first.
     * VirtualAlloc is non-clobbering if another thread wins the region. */
    if (!got) {
        const uint64_t starts[] = {0x80000000ull, 0x10000ull};
        const uint64_t ends[] = {0x100000000ull, 0x80000000ull};
        SYSTEM_INFO info;
        GetSystemInfo(&info);
        const uint64_t granularity = info.dwAllocationGranularity;
        for (i = 0; !got && i < 2; ++i) {
            uint64_t cursor = starts[i];
            while (cursor < ends[i]) {
                MEMORY_BASIC_INFORMATION region;
                if (!VirtualQuery((void *)(uintptr_t)cursor, &region, sizeof(region))) break;
                uint64_t end = (uint64_t)(uintptr_t)region.BaseAddress + region.RegionSize;
                if (end <= cursor) break;
                if (end > ends[i]) end = ends[i];
                uint64_t start = (cursor + granularity - 1) & ~(granularity - 1);
                if (region.State == MEM_FREE && start < end && size <= end - start) {
                    got = VirtualAlloc((void *)(uintptr_t)start, size, allocationType, PAGE_READWRITE);
                    if (got) break;
                }
                cursor = end;
            }
        }
    }
    if (!got) {
        got = VirtualAlloc(NULL, size, allocationType, PAGE_READWRITE);
        if (!got) {
            return NULL; /* caller (arena.c) keeps its own FATAL+exit policy */
        }
        if (!mp6_host_range_below_4gb(got, size)) {
            fprintf(stderr,
                    "[ERROR] mp6_host_arena_reserve: OS-picked range %p (+%zu bytes) is not "
                    "entirely below 4GB; refusing it\n",
                    got, size);
            VirtualFree(got, 0, MEM_RELEASE);
            return NULL;
        }
    }
    return got;
}

void *mp6_host_win32_coro_pool(void)
{
    if (!g_preparedCoroPool)
        g_preparedCoroPool = mp6_find_low_region(MP6_CORO_POOL_BASE, MP6_CORO_POOL_SIZE, MEM_RESERVE);
    return g_preparedCoroPool;
}

void *mp6_host_win32_coro_slot(int slot)
{
    if (!g_preparedCoroPool || slot < 0 || slot >= MP6_CORO_MAX_SLOTS) return NULL;
    /* Committing an existing slot again leaves its contents intact. Keep it
     * committed for reuse so pointers into a suspended stack stay valid. */
    void *address = (uint8_t *)g_preparedCoroPool + (size_t)slot * MP6_CORO_SLOT_SIZE;
    return VirtualAlloc(address, MP6_CORO_SLOT_SIZE, MEM_COMMIT, PAGE_READWRITE);
}

int mp6_host_memory_prepare(void)
{
    if (g_preparedGameArena) return 1;
#ifndef MP6_CORO_FIBERS
    /* Claim the fixed stack range first so a relocated large arena cannot
     * consume it. Neither reservation charges the game's RAM commitment. */
    if (!mp6_host_win32_coro_pool()) return 0;
#endif
    g_preparedGameArena = mp6_find_low_region(0, MP6_ARENA_EXPANDED_BYTES, MEM_RESERVE);
    if (!g_preparedGameArena) {
        if (g_preparedCoroPool) VirtualFree(g_preparedCoroPool, 0, MEM_RELEASE);
        g_preparedCoroPool = NULL;
        return 0;
    }
    printf("[BOOT] low address space reserved before graphics: game=%p (max %u MB), coro=%p\n",
           g_preparedGameArena, MP6_ARENA_EXPANDED_BYTES / (1024u * 1024u), g_preparedCoroPool);
    return 1;
}

void *mp6_host_arena_reserve(uintptr_t preferredBase, size_t size)
{
    void *prepared = NULL;
    size_t capacity = 0;
    if (preferredBase == 0 && g_preparedGameArena) {
        prepared = g_preparedGameArena;
        capacity = MP6_ARENA_EXPANDED_BYTES;
    } else if (preferredBase == MP6_CORO_POOL_BASE && g_preparedCoroPool) {
        prepared = g_preparedCoroPool;
        capacity = MP6_CORO_POOL_SIZE;
    }
    if (prepared) {
        if (size == 0 || size > capacity || !mp6_host_range_below_4gb(prepared, size)) return NULL;
        void *result = VirtualAlloc(prepared, size, MEM_COMMIT, PAGE_READWRITE);
        if (result && prepared == g_preparedGameArena) {
            g_gameArenaEnd = (unsigned char *)result + size;
            g_deferredSpace = 0;
        }
        return result;
    }
    return mp6_find_low_region(preferredBase, size, MEM_RESERVE | MEM_COMMIT);
}

int mp6_host_image_below_4gb(void)
{
    /* Same GetModuleHandle/GetModuleInformation pair the crash section
     * below uses for the module range. */
    HMODULE hMod = GetModuleHandle(NULL);
    MODULEINFO modInfo;
    memset(&modInfo, 0, sizeof(modInfo));
    if (!GetModuleInformation(GetCurrentProcess(), hMod, &modInfo, sizeof(modInfo))) {
        return 0; /* cannot prove the invariant */
    }
    return mp6_host_range_below_4gb((const void *)hMod, modInfo.SizeOfImage);
}

/* The image's writable sections (globals and BSS) for savestates, from the
 * mapped PE headers. Uses VirtualSize, not SizeOfRawData (BSS tails exist only
 * in memory), and skips DISCARDABLE sections (possibly unmapped). The carve-out
 * section is reported too; savestate.c excludes it by name. Returns the count
 * written, 0 on failure. */
int mp6_host_image_writable_sections(Mp6HostImageSection *out, int maxOut)
{
    HMODULE hMod;
    IMAGE_DOS_HEADER *dos;
    IMAGE_NT_HEADERS *nt;
    IMAGE_SECTION_HEADER *sec;
    int i, n = 0;

    if (out == NULL || maxOut <= 0) {
        return 0;
    }
    hMod = GetModuleHandle(NULL);
    if (hMod == NULL) {
        return 0;
    }
    dos = (IMAGE_DOS_HEADER *)hMod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return 0;
    }
    nt = (IMAGE_NT_HEADERS *)((BYTE *)hMod + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return 0;
    }
    sec = IMAGE_FIRST_SECTION(nt);
    for (i = 0; i < (int)nt->FileHeader.NumberOfSections && n < maxOut; i++) {
        DWORD ch = sec[i].Characteristics;
        if (!(ch & IMAGE_SCN_MEM_WRITE) || (ch & IMAGE_SCN_MEM_DISCARDABLE)) {
            continue;
        }
        if (sec[i].Misc.VirtualSize == 0) {
            continue;
        }
        memset(out[n].name, 0, sizeof(out[n].name));
        memcpy(out[n].name, sec[i].Name, 8); /* PE names are 8 bytes, NOT NUL-terminated when exactly 8 */
        out[n].addr = (void *)((BYTE *)hMod + sec[i].VirtualAddress);
        out[n].size = (size_t)sec[i].Misc.VirtualSize;
        n++;
    }
    return n;
}

/* =======================================================================
 * Paths & filesystem
 * ======================================================================= */

/* The disc tree relative to the exe, not the working directory, so a
 * double-click or a moved workspace still finds it. 0 only when fst.bin is
 * found; the caller falls back to the build-time paths. */
int mp6_host_disc_root(char *buf, size_t n)
{
    wchar_t exeWide[MP6_WINDOWS_PATH_WCHARS];
    char exeDir[1200];
    char candidateRoot[1200];
    char candidateFst[1200];
    DWORD len;
    char *lastSlash;
    char *p;
    FILE *probe;

    len = GetModuleFileNameW(NULL, exeWide,
                             (DWORD)(sizeof(exeWide) / sizeof(exeWide[0])));
    if (len == 0 || len >= sizeof(exeWide) / sizeof(exeWide[0]) ||
        mp6_wide_to_utf8_path(exeWide, exeDir, sizeof(exeDir)) != 0) {
        return -1; /* failed, non-UTF8, or beyond the explicit path cap */
    }
    /* exeDir is ".../port/mp6-native/build/mp6native.exe" -- strip the
     * filename to get the exe's own directory. Handle both separators:
     * GetModuleFileNameW normally returns '\\', but staying defensive here
     * costs nothing. */
    lastSlash = strrchr(exeDir, '\\');
    p = strrchr(exeDir, '/');
    if (p && (!lastSlash || p > lastSlash)) lastSlash = p;
    if (!lastSlash) return -1;
    *lastSlash = '\0';

    /* A portable build only probes the launcher's content folder. Local
     * builds can also find the source checkout layout. Verify the FST first. */
    {
        static const char *const candidates[] = {
#if defined(MP6_PORTABLE_PLAYER)
            "content/GP6E01",
#else
            "../../../external_refs/repos/marioparty6/orig/GP6E01",
            "../../../external_refs/repos/marioparty6-pin/orig/GP6E01",
#endif
        };
        size_t i;
        for (i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
            if (mp6_path_join_checked(candidateRoot, sizeof(candidateRoot),
                                      exeDir, candidates[i]) != 0 ||
                mp6_path_join_checked(candidateFst, sizeof(candidateFst),
                                      candidateRoot, "sys/fst.bin") != 0) {
                continue;
            }
            probe = mp6_fopen_utf8(candidateFst, "rb");
            if (!probe) {
                continue; /* not there -- try the next known checkout name */
            }
            fclose(probe);
            return mp6_path_copy_checked(buf, n, candidateRoot);
        }
    }
    return -1; /* not this repo's layout -- caller keeps its fallback */
}

int mp6_host_save_dir(char *buf, size_t n)
{
    /* The cwd-relative "saves" -- see host.h for why this is deliberately
     * not "<exe>/saves" (existing save layouts are cwd-relative). */
    if (n < sizeof("saves")) return -1;
    memcpy(buf, "saves", sizeof("saves"));
    return 0;
}

int mp6_host_pref_dir(char *buf, size_t n)
{
    /* The cwd (see host.h). */
    if (n < sizeof(".")) return -1;
    memcpy(buf, ".", sizeof("."));
    return 0;
}

int mp6_host_mkdir(const char *path)
{
    wchar_t widePath[MP6_WINDOWS_PATH_WCHARS];
    DWORD attrs;
    if (path == NULL || path[0] == '\0' ||
        mp6_utf8_to_wide_full_path(path, widePath, MP6_WINDOWS_PATH_WCHARS) != 0) return -1;
    if (!CreateDirectoryW(widePath, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return -1;
    attrs = GetFileAttributesW(widePath);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return -1;
    }
    return 0;
}

uint64_t mp6_host_process_id(void)
{
    return (uint64_t)GetCurrentProcessId();
}


int mp6_host_sync_file_path(const char *path)
{
    wchar_t widePath[MP6_WINDOWS_PATH_WCHARS];
    HANDLE h;
    int ok;
    if (path == NULL ||
        mp6_utf8_to_wide_full_path(path, widePath, MP6_WINDOWS_PATH_WCHARS) != 0) return -1;
    h = CreateFileW(widePath, GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    ok = FlushFileBuffers(h) ? 0 : -1;
    if (!CloseHandle(h)) ok = -1;
    return ok;
}

int mp6_host_atomic_replace_file(const char *replacement, const char *destination)
{
    wchar_t wideReplacement[MP6_WINDOWS_PATH_WCHARS];
    wchar_t wideDestination[MP6_WINDOWS_PATH_WCHARS];
    DWORD attrs;
    if (replacement == NULL || destination == NULL ||
        mp6_utf8_to_wide_full_path(replacement, wideReplacement, MP6_WINDOWS_PATH_WCHARS) != 0 ||
        mp6_utf8_to_wide_full_path(destination, wideDestination, MP6_WINDOWS_PATH_WCHARS) != 0) return -1;
    attrs = GetFileAttributesW(wideDestination);
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        /* ReplaceFile is the Windows transaction intended for this exact
         * operation: the old destination remains the destination unless the
         * replacement succeeds. It also preserves the destination's ACLs. */
        if (ReplaceFileW(wideDestination, wideReplacement, NULL, REPLACEFILE_WRITE_THROUGH,
                         NULL, NULL)) {
            return 0;
        }
        return -1;
    }
    if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) {
        return -1;
    }
    /* First save into an empty slot. MOVEFILE_REPLACE_EXISTING closes the
     * existence race between the probe above and this call. */
    return MoveFileExW(wideReplacement, wideDestination,
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : -1;
}

/* Fiber coroutine backend, only with -DMP6_CORO_FIBERS (the default is
 * arena-backed minicoro in coro_arena.c, since fiber stacks can't be placed
 * below 4 GB). Exactly one backend links; the scheduler is shared. */
#ifdef MP6_CORO_FIBERS

struct Mp6Coro {
    void *fiber;         /* Windows fiber handle */
    void (*fn)(void *);  /* entry, run on first switch-in */
    void *arg;
};

static int   g_threadIsFiber;
static void *g_dispatcherFiber; /* who to switch back to on mp6_coro_switch(NULL) */

static void WINAPI mp6_coro_fiber_entry(void *param)
{
    Mp6Coro *c = (Mp6Coro *)param;
    c->fn(c->arg);
    /* Never reached: every coro entry (process_native.c's
     * ProcessTrampoline) FATALs before returning. A fiber entry that
     * returned would end the whole THREAD (win32 rule), so there is
     * nothing graceful to do here anyway. */
}

Mp6Coro *mp6_coro_create(void (*fn)(void *), void *arg, void *stack, size_t stack_size)
{
    Mp6Coro *c;
    (void)stack; /* fiber backend: stacks are OS-managed (host.h contract);
                  * caller-provided storage is for the arena backend. */
    c = (Mp6Coro *)calloc(1, sizeof(*c));
    if (!c) {
        fprintf(stderr, "[FATAL] host_win32: out of memory allocating an Mp6Coro\n");
        exit(1);
    }
    c->fn = fn;
    c->arg = arg;
    c->fiber = CreateFiber(stack_size, mp6_coro_fiber_entry, c);
    if (!c->fiber) {
        /* The "process_native" prefix is deliberate: process creation is
         * the failing operation at the only call site. */
        fprintf(stderr, "[FATAL] process_native: CreateFiber failed (GetLastError=%lu)\n", GetLastError());
        exit(1);
    }
    return c;
}

void mp6_coro_switch(Mp6Coro *to)
{
    if (to) {
        /* Dispatcher side: remember the previous dispatcher pointer
         * (dispatch nests strictly; see process_native.c), lazily convert
         * this thread to a fiber once, publish ourselves as "the
         * dispatcher", run the target until it yields, restore. */
        void *savedDispatcher = g_dispatcherFiber;
        if (!g_threadIsFiber) {
            ConvertThreadToFiber(NULL);
            g_threadIsFiber = 1;
        }
        g_dispatcherFiber = GetCurrentFiber();
        SwitchToFiber(to->fiber);
        g_dispatcherFiber = savedDispatcher;
    } else {
        /* Process side: plain fiber switch straight back to whichever
         * context is CURRENTLY the dispatcher. Resumes exactly where it
         * left off (full stack state intact) the next time this coroutine
         * is switched to again. */
        SwitchToFiber(g_dispatcherFiber);
    }
}

void mp6_coro_destroy(Mp6Coro *c)
{
    if (!c) return;
    /* DeleteFiber on the fiber you're currently running on is invalid per
     * Win32 -- both call sites run on the dispatcher context and only ever
     * destroy a dormant coro (see process_native.c). */
    if (c->fiber) DeleteFiber(c->fiber);
    free(c);
}

/* Savestate accessors, fiber-backend edition: report "no capturable pool."
 * Fiber stacks are OS-placed (that is exactly why this backend is not the
 * default -- they are not guaranteed below 4 GB), so their addresses are
 * not reproducible across runs and a cross-session savestate cannot be
 * honest about them. Reporting an empty pool makes mp6_savestate_capture()
 * refuse up front with a clear message, rather than writing a state file
 * that would restore onto different stack addresses. Defined (not omitted)
 * because host.h is a shared seam -- see the same rule in host_android.c. */
void  *mp6_coro_pool_base(void) { return NULL; }
size_t mp6_coro_pool_size(void) { return 0; }
size_t mp6_coro_slot_size(void) { return 0; }
int    mp6_coro_slot_count(void) { return 0; }
int    mp6_coro_slot_in_use(int slot) { (void)slot; return 0; }
int    mp6_coro_slots_peak(void) { return 0; }
void  *mp6_coro_slot_addr(int slot) { (void)slot; return NULL; }
void   mp6_coro_savestate_precapture(void) {}
int    mp6_coro_savestate_rehydrate(void) { return 0; }

#endif /* MP6_CORO_FIBERS -- else src/host/coro_arena.c provides mp6_coro_* */

/* =======================================================================
 * Mutex / threads
 * Mutexes: msm_bridge.c's CRITICAL_SECTION pair (g_mixerLock/g_grpLock)
 * behind caller-provided storage. Threads: the opt-in leak-stress
 * CreateThread sites, same detached process-lifetime shape.
 * ======================================================================= */

/* Mp6Mutex must be able to hold a CRITICAL_SECTION (40 bytes on x64). */
typedef char mp6_host_mutex_size_check[
    (sizeof(CRITICAL_SECTION) <= sizeof(((Mp6Mutex *)0)->opaque)) ? 1 : -1];

void mp6_host_mutex_init(Mp6Mutex *m)
{
    InitializeCriticalSection((CRITICAL_SECTION *)m->opaque);
}

void mp6_host_mutex_lock(Mp6Mutex *m)
{
    EnterCriticalSection((CRITICAL_SECTION *)m->opaque);
}

void mp6_host_mutex_unlock(Mp6Mutex *m)
{
    LeaveCriticalSection((CRITICAL_SECTION *)m->opaque);
}

typedef struct {
    void (*fn)(void *);
    void *arg;
} Mp6HostThreadThunk;

int mp6_host_sem_init(Mp6Sem *s)
{
    HANDLE h = CreateSemaphoreW(NULL, 0, 0x7fffffff, NULL);
    s->opaque[0] = h;
    return h != NULL;
}

void mp6_host_sem_post(Mp6Sem *s)
{
    ReleaseSemaphore((HANDLE)s->opaque[0], 1, NULL);
}

void mp6_host_sem_wait(Mp6Sem *s)
{
    WaitForSingleObject((HANDLE)s->opaque[0], INFINITE);
}

int mp6_host_sem_wait_until_ns(Mp6Sem *s, uint64_t deadlineNs)
{
    /* The thread's high-resolution timer beside the semaphore: a plain
     * timeout is in whole milliseconds of the system's timer period. */
    static _Thread_local HANDLE t_timer;
    HANDLE handles[2];
    LARGE_INTEGER due;
    const int64_t wait = (int64_t)deadlineNs - (int64_t)mp6_host_monotonic_ns();
    handles[0] = (HANDLE)s->opaque[0];
    if (wait <= 0) return WaitForSingleObject(handles[0], 0) == WAIT_OBJECT_0;
    if (t_timer == NULL) {
        t_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (t_timer == NULL) t_timer = INVALID_HANDLE_VALUE;
    }
    due.QuadPart = -(wait / 100 > 0 ? wait / 100 : 1); /* relative, in 100 ns units */
    if (t_timer == INVALID_HANDLE_VALUE || !SetWaitableTimerEx(t_timer, &due, 0, NULL, NULL, NULL, 0)) {
        return WaitForSingleObject(handles[0], (DWORD)((wait + 999999) / 1000000)) == WAIT_OBJECT_0;
    }
    handles[1] = t_timer;
    return WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0;
}

int mp6_host_cpu_count(void)
{
    DWORD_PTR process = 0, system = 0;
    int n = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system)) {
        for (; process; process &= process - 1) n++;
    }
    return n > 0 ? n : 1;
}

static DWORD WINAPI mp6_host_thread_entry(LPVOID param)
{
    Mp6HostThreadThunk t = *(Mp6HostThreadThunk *)param;
    free(param);
    t.fn(t.arg);
    return 0;
}

void mp6_host_thread_frame_priority(void)
{
    THREAD_POWER_THROTTLING_STATE state;
    memset(&state, 0, sizeof(state));
    state.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0; /* never throttled: not an efficiency-core job */
    (void)SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &state, sizeof(state));
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
}

int64_t mp6_host_display_vsync_ns(void)
{
    {
        /* The compositor's last vertical blank, on the clock
         * mp6_host_monotonic_ns reads. dwmapi is looked up at run time (no
         * new import); 0 when composition gives no time. */
        typedef HRESULT(WINAPI * TimingFn)(HWND, DWM_TIMING_INFO *);
        static TimingFn s_timing;
        static int s_looked;
        static LARGE_INTEGER s_freq;
        DWM_TIMING_INFO info;
        if (!s_looked) {
            HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
            s_looked = 1;
            if (dwm != NULL) s_timing = (TimingFn)(void *)GetProcAddress(dwm, "DwmGetCompositionTimingInfo");
            QueryPerformanceFrequency(&s_freq);
        }
        if (s_timing == NULL || s_freq.QuadPart <= 0) return 0;
        memset(&info, 0, sizeof(info));
        info.cbSize = sizeof(info);
        if (FAILED(s_timing(NULL, &info)) || info.qpcVBlank == 0) return 0;
        {
            const uint64_t c = (uint64_t)info.qpcVBlank, f = (uint64_t)s_freq.QuadPart;
            return (int64_t)((c / f) * 1000000000ull + (c % f) * 1000000000ull / f);
        }
    }
}

void mp6_host_thread_name(const char *name)
{
    (void)name;
}

int mp6_host_thread_start(void (*fn)(void *), void *arg)
{
    Mp6HostThreadThunk *t = (Mp6HostThreadThunk *)malloc(sizeof(*t));
    HANDLE h;
    if (!t) {
        return (int)ERROR_NOT_ENOUGH_MEMORY;
    }
    t->fn = fn;
    t->arg = arg;
    h = CreateThread(NULL, 0, mp6_host_thread_entry, t, 0, NULL);
    if (!h) {
        DWORD err = GetLastError();
        free(t);
        return err ? (int)err : -1; /* callers print this as GetLastError */
    }
    /* Deliberately NOT CloseHandle(h): these are opt-in test threads
     * whose loops never return, and leakgate.py's handle-count diagnostic
     * observes this accounting -- a stable count either way (host.h
     * contract). */
    return 0;
}

/* =======================================================================
 * Read-only content files: positional reads on a shared handle
 * ======================================================================= */

struct Mp6HostFile {
    HANDLE handle;
};

Mp6HostFile *mp6_host_file_open(const char *utf8Path)
{
    wchar_t widePath[MP6_WINDOWS_PATH_WCHARS];
    Mp6HostFile *f;
    HANDLE h;
    if (utf8Path == NULL ||
        mp6_utf8_to_wide_full_path(utf8Path, widePath, MP6_WINDOWS_PATH_WCHARS) != 0) {
        return NULL;
    }
    h = CreateFileW(widePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    f = (Mp6HostFile *)malloc(sizeof(*f));
    if (f == NULL) {
        CloseHandle(h);
        return NULL;
    }
    f->handle = h;
    return f;
}

int64_t mp6_host_file_size(Mp6HostFile *f)
{
    LARGE_INTEGER size;
    if (f == NULL || !GetFileSizeEx(f->handle, &size)) return -1;
    return (int64_t)size.QuadPart;
}

int64_t mp6_host_file_read_at(Mp6HostFile *f, void *dst, size_t len, uint64_t offset)
{
    size_t done = 0;
    if (f == NULL || (dst == NULL && len > 0)) return -1;
    while (done < len) {
        OVERLAPPED at;
        DWORD want = (len - done) > 0x40000000u ? 0x40000000u : (DWORD)(len - done);
        DWORD got = 0;
        uint64_t pos = offset + done;
        memset(&at, 0, sizeof(at));
        at.Offset = (DWORD)pos;
        at.OffsetHigh = (DWORD)(pos >> 32);
        if (!ReadFile(f->handle, (char *)dst + done, want, &got, &at)) {
            if (GetLastError() == ERROR_HANDLE_EOF) break;
            return -1;
        }
        if (got == 0) break;
        done += got;
    }
    return (int64_t)done;
}

void mp6_host_file_close(Mp6HostFile *f)
{
    if (f == NULL) return;
    CloseHandle(f->handle);
    free(f);
}

int mp6_host_file_prefetch(const char *utf8Path, uint64_t offset, uint64_t len)
{
    (void)utf8Path;
    (void)offset;
    (void)len;
    return 0; /* a local disk: the OS cache already reads ahead */
}

#if MP6_INPUT_SCRIPTS
/* =======================================================================
 * Diagnostics: mp6_host_rss_bytes
 * ======================================================================= */

size_t mp6_host_rss_bytes(void)
{
    PROCESS_MEMORY_COUNTERS pmc;
    memset(&pmc, 0, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return 0; /* callers fail open */
    }
    return (size_t)pmc.WorkingSetSize;
}

/* =======================================================================
 * Crash handler: SetUnhandledExceptionFilter prints the faulting address and a
 * symbolized stack walk (dbghelp, using the PDB next to the fixed-base exe). */

static bool mp6_sym_ensure_ready(void);

static void mp6_print_symbol(DWORD64 addr, const char *label)
{
    char text[700];
    mp6_symbolize_addr((void *)(uintptr_t)addr, text, sizeof(text));
    fprintf(stderr, "  %s 0x%016llX: %s\n", label, (unsigned long long)addr, text);
    fflush(stderr);
}

static LONG WINAPI mp6_crash_filter(EXCEPTION_POINTERS *ep)
{
    HANDLE proc = GetCurrentProcess();
    HANDLE thread = GetCurrentThread();
    CONTEXT walkContext;
    STACKFRAME64 frame;
    DWORD machineType;

    fprintf(stderr, "\n[MP6-CRASH] Unhandled exception 0x%08lX at address 0x%p\n",
            ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress);
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        ep->ExceptionRecord->NumberParameters >= 2) {
        fprintf(stderr, "[MP6-CRASH] Access violation %s address 0x%p\n",
                ep->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
                (void *)ep->ExceptionRecord->ExceptionInformation[1]);
    }
    fprintf(stderr, "[MP6-CRASH] main module base=0x%llX\n",
            (unsigned long long)(uintptr_t)GetModuleHandle(NULL));
    fflush(stderr);

    /* One dbghelp session per process: a second SymInitialize on the same
     * handle fails, so the filter shares mp6_symbolize_addr's. */
    if (!mp6_sym_ensure_ready()) {
        fprintf(stderr, "[MP6-CRASH] dbghelp init failed -- no symbols available\n");
        fflush(stderr);
        return EXCEPTION_EXECUTE_HANDLER;
    }

    mp6_print_symbol((DWORD64)(uintptr_t)ep->ExceptionRecord->ExceptionAddress, "fault @");

    /* StackWalk64 modifies its context. Keep the exception context intact for Windows. */
    walkContext = *ep->ContextRecord;
    memset(&frame, 0, sizeof(frame));
#if defined(_M_X64) || defined(__x86_64__)
    machineType = IMAGE_FILE_MACHINE_AMD64;
    frame.AddrPC.Offset = walkContext.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = walkContext.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = walkContext.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;
#else
    machineType = IMAGE_FILE_MACHINE_I386;
    frame.AddrPC.Offset = walkContext.Eip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = walkContext.Ebp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = walkContext.Esp;
    frame.AddrStack.Mode = AddrModeFlat;
#endif

    fprintf(stderr, "[MP6-CRASH] stack walk:\n");
    fflush(stderr);
    {
        int i;
        for (i = 0; i < 32; i++) {
            if (!StackWalk64(machineType, proc, thread, &frame, &walkContext, NULL,
                              SymFunctionTableAccess64, SymGetModuleBase64, NULL)) {
                break;
            }
            if (frame.AddrPC.Offset == 0) break;
            mp6_print_symbol(frame.AddrPC.Offset, "  frame");
        }
    }
    fflush(stderr);

    return EXCEPTION_EXECUTE_HANDLER; /* let the process terminate after printing */
}


/* MP6_CPU_EXCLUDE=8,9 keeps the game (and every thread it starts later:
 * Dawn, audio, decode-ahead workers) off those logical CPUs, as the build
 * tools already do (tools/host_cpus.py). For machines with a faulty core. */
static void mp6_cpu_exclude_apply(void)
{
    const char *e = getenv("MP6_CPU_EXCLUDE");
    DWORD_PTR process = 0, system = 0, remove = 0;
    if (!e || !e[0] || !GetProcessAffinityMask(GetCurrentProcess(), &process, &system)) return;
    while (*e) {
        char *end;
        unsigned long cpu = strtoul(e, &end, 10);
        if (end == e) {
            e++;
            continue;
        }
        if (cpu < sizeof(DWORD_PTR) * 8) remove |= (DWORD_PTR)1 << cpu;
        e = end;
    }
    if ((process & ~remove) != 0 && (process & remove) != 0)
        SetProcessAffinityMask(GetCurrentProcess(), process & ~remove);
}

/* MP6_CRASH_VEH=1: report faults from a vectored handler too. A fault on a
 * coroutine stack never reaches the unhandled-exception filter (the thread's
 * recorded stack bounds do not cover it, so dispatch gives up and the
 * process just dies); vectored handlers run before that check. Opt-in:
 * they also see first-chance exceptions that drivers raise and handle. */
static LONG WINAPI mp6_crash_vectored(EXCEPTION_POINTERS *ep)
{
    switch (ep->ExceptionRecord->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        mp6_crash_filter(ep);
        TerminateProcess(GetCurrentProcess(), ep->ExceptionRecord->ExceptionCode);
        break;
    default:
        break;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void mp6_host_crash_install(void)
{
    const char *veh = getenv("MP6_CRASH_VEH");
    SetUnhandledExceptionFilter(mp6_crash_filter);
    if (veh && veh[0] == '1') AddVectoredExceptionHandler(1, mp6_crash_vectored);
    mp6_cpu_exclude_apply();
}

/* Lazy dbghelp init, shared by mp6_symbolize_addr (mp6_boot.h) and the crash
 * filter. */
static bool s_mp6SymReady = false;
static bool s_mp6SymAttempted = false;

static bool mp6_sym_ensure_ready(void)
{
    HANDLE proc;
    if (s_mp6SymAttempted) {
        return s_mp6SymReady;
    }
    s_mp6SymAttempted = true;
    proc = GetCurrentProcess();

    /* SYMOPT_LOAD_ANYTHING, together with the real file handle passed to
     * SymLoadModuleEx, is what makes dbghelp resolve this module's symbols
     * (its PDB check otherwise rejects them). fInvadeProcess=FALSE plus the
     * explicit load: auto-invade resolves system DLL frames but not this
     * process's own main module. */
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_ANYTHING);
    if (!SymInitialize(proc, NULL, FALSE)) {
        return false;
    }
    {
        wchar_t exePath[MP6_WINDOWS_PATH_WCHARS];
        HMODULE hMod = GetModuleHandle(NULL);
        DWORD64 imgBase = (DWORD64)(uintptr_t)hMod;
        MODULEINFO modInfo;
        DWORD modSize = 0;

        memset(&modInfo, 0, sizeof(modInfo));
        if (GetModuleInformation(proc, hMod, &modInfo, sizeof(modInfo))) {
            modSize = modInfo.SizeOfImage;
        }
        {
            DWORD exeLen = GetModuleFileNameW(NULL, exePath,
                                              MP6_WINDOWS_PATH_WCHARS);
            if (exeLen > 0 && exeLen < MP6_WINDOWS_PATH_WCHARS) {
            /* A real, already-open file handle lets dbghelp read the PE debug
             * directory directly. Left open: this runs once per process. */
            HANDLE hExeFile = CreateFileW(exePath, GENERIC_READ, FILE_SHARE_READ,
                                          NULL, OPEN_EXISTING, 0, NULL);
            SymLoadModuleExW(proc,
                             hExeFile != INVALID_HANDLE_VALUE ? hExeFile : NULL,
                             exePath, NULL, imgBase, modSize, NULL, 0);
            }
        }
    }
    s_mp6SymReady = true;
    return true;
}

/* The sampler names a frame in a DLL other than the game by its module
 * ("[webgpu_dawn.dll]") unless that DLL's symbols are loaded. A DLL with its
 * PDB beside it (a locally built Dawn, the upscaler helper) is loaded the
 * first time one of its addresses is named; others stay as they are, so
 * system frames keep their [module call] names. Returns whether symbols for
 * the module were loaded now. */
static bool mp6_sym_load_module_with_pdb(HMODULE mod)
{
    static HMODULE s_tried[32];
    static int s_triedCount;
    static SRWLOCK s_lock = SRWLOCK_INIT;
    wchar_t path[MP6_WINDOWS_PATH_WCHARS];
    wchar_t pdb[MP6_WINDOWS_PATH_WCHARS];
    MODULEINFO info;
    DWORD len;
    wchar_t *dot;
    bool loaded = false;
    int i;
    if (mod == NULL || mod == GetModuleHandle(NULL)) return false;
    AcquireSRWLockExclusive(&s_lock);
    for (i = 0; i < s_triedCount; ++i) {
        if (s_tried[i] == mod) {
            ReleaseSRWLockExclusive(&s_lock);
            return false;
        }
    }
    if (s_triedCount < (int)(sizeof(s_tried) / sizeof(s_tried[0]))) s_tried[s_triedCount++] = mod;
    ReleaseSRWLockExclusive(&s_lock);
    len = GetModuleFileNameW(mod, path, MP6_WINDOWS_PATH_WCHARS);
    if (len == 0 || len >= MP6_WINDOWS_PATH_WCHARS) return false;
    memcpy(pdb, path, (len + 1) * sizeof(wchar_t));
    dot = wcsrchr(pdb, L'.');
    if (dot == NULL || (size_t)(dot - pdb) + 5 > MP6_WINDOWS_PATH_WCHARS) return false;
    wcscpy(dot, L".pdb");
    if (GetFileAttributesW(pdb) == INVALID_FILE_ATTRIBUTES) return false;
    memset(&info, 0, sizeof(info));
    if (!GetModuleInformation(GetCurrentProcess(), mod, &info, sizeof(info))) return false;
    if (!mp6_sym_ensure_ready()) return false;
    {
        HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        loaded = SymLoadModuleExW(GetCurrentProcess(), file != INVALID_HANDLE_VALUE ? file : NULL, path, NULL,
                                  (DWORD64)(uintptr_t)mod, info.SizeOfImage, NULL, 0) != 0;
    }
    return loaded;
}

void mp6_symbolize_addr(void *addr, char *outBuf, size_t outBufSz)
{
    HANDLE proc = GetCurrentProcess();
    char buf[sizeof(SYMBOL_INFO) + 512];
    SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
    DWORD64 disp = 0;
    IMAGEHLP_LINE64 line;
    DWORD lineDisp = 0;
    static SRWLOCK s_symLock = SRWLOCK_INIT;
    BOOLEAN locked = FALSE;
    int tries;

    if (outBufSz == 0) {
        return;
    }
    outBuf[0] = '\0';
    /* dbghelp takes one caller at a time, and the sampler names addresses on
     * its own thread. A crash inside it must still get its report, so a
     * caller that cannot get the lock in 200 ms goes ahead without it. */
    for (tries = 0; tries < 200 && !(locked = TryAcquireSRWLockExclusive(&s_symLock)); tries++) Sleep(1);
    if (!mp6_sym_ensure_ready()) {
        snprintf(outBuf, outBufSz, "<no symbols: dbghelp init failed>");
        if (locked) ReleaseSRWLockExclusive(&s_symLock);
        return;
    }

    memset(buf, 0, sizeof(buf));
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 512;

    {
        /* A frame in a DLL with its PDB beside it gets named too. */
        HMODULE owner = NULL;
        if (!SymFromAddr(proc, (DWORD64)(uintptr_t)addr, &disp, sym) &&
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)addr, &owner))
            mp6_sym_load_module_with_pdb(owner);
        memset(buf, 0, sizeof(buf));
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 512;
    }
    if (SymFromAddr(proc, (DWORD64)(uintptr_t)addr, &disp, sym)) {
        memset(&line, 0, sizeof(line));
        line.SizeOfStruct = sizeof(line);
        if (SymGetLineFromAddr64(proc, (DWORD64)(uintptr_t)addr, &lineDisp, &line)) {
            snprintf(outBuf, outBufSz, "%s+0x%llx (%s:%lu)", sym->Name,
                     (unsigned long long)disp, line.FileName, line.LineNumber);
        } else {
            snprintf(outBuf, outBufSz, "%s+0x%llx", sym->Name, (unsigned long long)disp);
        }
    } else {
        HMODULE owner = NULL;
        char path[MAX_PATH] = "";
        const char *base;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)addr, &owner))
            GetModuleFileNameA(owner, path, sizeof(path));
        path[sizeof(path) - 1] = 0;
        base = strrchr(path, '\\');
        if (owner != NULL)
            snprintf(outBuf, outBufSz, "<no symbol for %p> (%s+0x%llx)", addr, base ? base + 1 : path,
                     (unsigned long long)((uintptr_t)addr - (uintptr_t)owner));
        else
            snprintf(outBuf, outBufSz, "<no symbol for %p>", addr);
    }
    if (locked) ReleaseSRWLockExclusive(&s_symLock);
}
#endif /* MP6_INPUT_SCRIPTS */
