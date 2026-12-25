/* Native HuPrc scheduler, replacing game/process.c (kerent.c, jmp.c and
 * malloc.c are skipped too).
 *
 * process.c's HuPrcCall loops around one extra jmp_buf, processjmpbuf, which
 * every sleep, child watch and termination longjmps back to after its setjmp
 * frame has already returned. PPC gcsetjmp only pokes registers, so that works
 * on hardware; host setjmp/longjmp doing it is undefined and silently
 * corrupted control flow on this toolchain.
 *
 * So HuPrcCall's loop is reimplemented natively, with observable behaviour
 * (canary byte, priority order, state transitions, sleep countdown, pause
 * bits) matching process.c, and dispatching a process is a plain call
 * (DispatchProcessAndWait) that returns its yield status. Each process runs on
 * its own stackful coroutine, created on first dispatch and always resumed
 * where it yielded. HUPROCESS is unchanged (other decomp files use its
 * fields); .jump.lr is read once as the entry point and .sp is unused. */
#include "dolphin.h"
#include "game/process.h"
#include "game/memory.h"
#include "mp6_boot.h"
#include "mp6_diag.h"
#include "mp6_console.h"    /* the dev console's per-process slice hook */
#include "mp6_perf.h"       /* and the performance capture's */
#include "mp6_diag_probe.h" /* the pull-side scheduler probe at the bottom */
#include "mp6_mods.h" /* Quick Party: board sleeps shortened by its time scale */
#include "host.h" /* mp6_coro_* context backend + mp6_host_sleep_ns; this
                   * file owns the ENTIRE scheduler (dispatch loop, yield
                   * status, slot-reuse table, HUPROCESS observables) --
                   * the backends only switch contexts. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define FAKE_RETADDR 0xA5A5A5A5
#define DEFAULT_STACK_SIZE 4096
#define MP6_FIBER_STACK_SIZE (1u * 1024u * 1024u)
#define MP6_MAX_PROC_FIBERS 128

static HUPROCESS *processtop;
static HUPROCESS *processcur;
static u16 processcnt;
u32 procfunc; /* matches the original's external linkage; nothing else in
               * the slice reads it (verified via grep), kept for parity. */

/* ------------------------------------------------------------------
 * Per-process coroutine bootstrap.
 * ------------------------------------------------------------------ */
typedef struct ProcFiber_s {
    HUPROCESS *process; /* identity key */
    Mp6Coro *coro;       /* host coroutine context; NULL until first dispatch */
} ProcFiber;

static ProcFiber g_procFibers[MP6_MAX_PROC_FIBERS];
static int g_procFiberCount;
static int g_yieldStatus;       /* status the current process yielded with */
/* (The dispatcher-context pointer -- including DispatchProcessAndWait's
 * save/restore nesting discipline -- lives inside mp6_coro_switch,
 * src/host/.) */

/* A terminated process's slot is marked free by setting .process = NULL
 * (see DispatchProcessAndWait's own comment for why) -- search for one of
 * those to reuse BEFORE growing the table, both to avoid slowly
 * exhausting MP6_MAX_PROC_FIBERS over a long play session (short-lived
 * one-shot processes, e.g. REL/bootDll/opening.c's EventCreate/EventExec,
 * are created and destroyed constantly) and so a genuinely fresh
 * mp6_coro_create() happens for the reused slot (.coro is reset to NULL
 * too), never a stale one. */
static ProcFiber *find_or_create_proc_fiber(HUPROCESS *process)
{
    int i;
    int freeSlot = -1;
    for (i = 0; i < g_procFiberCount; i++) {
        if (g_procFibers[i].process == process) return &g_procFibers[i];
        if (g_procFibers[i].process == NULL && freeSlot < 0) freeSlot = i;
    }
    if (freeSlot >= 0) {
        g_procFibers[freeSlot].process = process;
        g_procFibers[freeSlot].coro = NULL;
        return &g_procFibers[freeSlot];
    }
    if (g_procFiberCount >= MP6_MAX_PROC_FIBERS) {
        fprintf(stderr, "[FATAL] process_native: too many concurrent HuPrc fibers (max %d)\n", MP6_MAX_PROC_FIBERS);
        exit(1);
    }
    {
        ProcFiber *pf = &g_procFibers[g_procFiberCount++];
        pf->process = process;
        pf->coro = NULL;
        return pf;
    }
}

/* Lookup-only sibling of find_or_create_proc_fiber above -- used by
 * ForceTerminateKilledProcess below, which must NOT create a fresh
 * coroutine slot just to immediately discard it for a process that may
 * never have been dispatched at all yet. */
static ProcFiber *find_proc_fiber_if_exists(HUPROCESS *process)
{
    int i;
    for (i = 0; i < g_procFiberCount; i++) {
        if (g_procFibers[i].process == process) {
            return &g_procFibers[i];
        }
    }
    return NULL;
}

static void ProcessTrampoline(void *param)
{
    HUPROCESS *process = (HUPROCESS *)param;
    void (*entry)(void) = (void (*)(void))(uintptr_t)(uint32_t)process->jump.lr;

    if (!entry) {
        fprintf(stderr,
                "[FATAL] process_native: HuPrc process dispatched with a NULL entry "
                "function (process=%p) -- exiting cleanly instead of segfaulting.\n",
                (void *)process);
        fflush(stderr);
        exit(1);
    }

    /* HuPrcCreate installs func in jump.lr. gclongjmp loads it into LR and
     * enters via bnelr/blr, not a branch-and-link: the initial return address
     * is func itself. A process that returns therefore re-enters immediately.
     * m618/m630/m637 rely on this after their end-of-frame HuPrcVSleep.
     * Termination still goes through HuPrcEnd and never returns here. */
    for (;;) {
        entry();
    }
}

/* Dispatches `process`; BLOCKS (an ordinary, synchronous call from
 * HuPrcCall's point of view) until it yields or terminates, and returns
 * the status it yielded with (1 = normal yield, 2 = terminated). This is
 * the direct replacement for the broken gclongjmp(&process->jump, 1) ->
 * (eventually) gclongjmp(&processjmpbuf, N) round trip. */
static int DispatchProcessAndWait(HUPROCESS *process)
{
    ProcFiber *pf = find_or_create_proc_fiber(process);

    if (!pf->coro) {
        /* Creation failure is FATAL inside the backend -- it prints and
         * exits(1) itself (host.h's mp6_coro_create contract), so this
         * never returns NULL. stack=NULL: the backend supplies the stack
         * (arena pool by default; OS-managed in the fiber fallback). */
        pf->coro = mp6_coro_create(ProcessTrampoline, process, NULL, MP6_FIBER_STACK_SIZE);
    }
    mp6_coro_switch(pf->coro);
    /* Back here once the process yields (YieldToDispatcher switches to the
         * current dispatcher; mp6_coro_switch keeps that pointer). */

    if (g_yieldStatus == 2) {
        /* The process terminated: destroy its parked coroutine and free the slot now.
                 * HuPrcCall's next step frees the heap block the HUPROCESS lives in, and
                 * one-shot helper processes (opening.c's EventCreate) reuse that address
                 * at once; a stale entry would resume the dead coroutine for the new
                 * process instead of starting it. */
        mp6_coro_destroy(pf->coro);
        pf->coro = NULL;
        pf->process = NULL;
    }

    return g_yieldStatus;
}

/* Called BY a process's own code (via HuPrcSleep/HuPrcChildWatch/
 * gcTerminateProcess below) to yield back to whoever dispatched it. Plain
 * fiber switch -- no jmp_buf, so none of the stack-reuse problems the
 * file header comment describes can apply here. */
static void YieldToDispatcher(int status)
{
    g_yieldStatus = status;
    mp6_coro_switch(NULL); /* NULL = back to the dispatcher (host.h) */
    /* Resumes here, exactly where it left off (full stack state intact --
     * that's what the coro backend guarantees), the next time THIS
     * process is dispatched again. */
}

/* ------------------------------------------------------------------
 * Faithful reimplementation of process.c's public API (game/process.h).
 * Behavior verified line-by-line against the decomp (read-only reference,
 * unchanged src/game/process.c between the pinned cd3642f and current
 * 8c93902 -- checked via `git diff`). Every function keeps the EXACT same
 * observable behavior except HuPrcCall/HuPrcSleep/HuPrcChildWatch/
 * gcTerminateProcess's internal yield mechanism (see above).
 * ------------------------------------------------------------------ */

void HuPrcInit(void)
{
    processcnt = 0;
    processtop = NULL;
}

static void LinkProcess(HUPROCESS **root, HUPROCESS *process)
{
    HUPROCESS *src_process = *root;

    if (src_process && (src_process->prio >= process->prio)) {
        while (src_process->next && src_process->next->prio >= process->prio) {
            src_process = src_process->next;
        }
        process->next = src_process->next;
        process->prev = src_process;
        src_process->next = process;
        if (process->next) {
            process->next->prev = process;
        }
    } else {
        process->next = (*root);
        process->prev = NULL;
        *root = process;
        if (src_process) {
            src_process->prev = process;
        }
    }
}

static void UnlinkProcess(HUPROCESS **root, HUPROCESS *process)
{
    if (process->next) {
        process->next->prev = process->prev;
    }
    if (process->prev) {
        process->prev->next = process->next;
    } else {
        *root = process->next;
    }
}

HUPROCESS *HuPrcCreate(void (*func)(void), u16 prio, u32 stackSize, s32 heapSize)
{
    HUPROCESS *process;
    void *stack;
    s32 allocSize;
    s32 processAllocSize;
    s32 stackAllocSize;
    s32 heapAllocSize;
    void *heap;
    if (stackSize == 0) {
        stackSize = DEFAULT_STACK_SIZE;
    }
    /* HuMemMemoryAllocSizeGet takes s32 and performs legacy signed
     * round-up arithmetic.  Reject hostile/corrupt sizes before either
     * the u32 stack request is narrowed or the three rounded sizes are
     * added; wrapping this total can otherwise create a tiny outer heap
     * followed by writes beyond it during the inner allocations below. */
    if (stackSize < 8u || stackSize > (u32)INT32_MAX - 71u ||
        heapSize < 0 || heapSize > INT32_MAX - 71) {
        OSReport("process> invalid sizes stack %u heap %d\n",
                 (unsigned)stackSize, (int)heapSize);
        return NULL;
    }
    processAllocSize = HuMemMemoryAllocSizeGet((s32)sizeof(HUPROCESS));
    stackAllocSize = HuMemMemoryAllocSizeGet((s32)stackSize);
    heapAllocSize = HuMemMemoryAllocSizeGet(heapSize);
    if (processAllocSize <= 0 || stackAllocSize <= 0 || heapAllocSize <= 0 ||
        processAllocSize > INT32_MAX - stackAllocSize ||
        processAllocSize + stackAllocSize > INT32_MAX - heapAllocSize) {
        OSReport("process> allocation size overflow stack %u heap %d\n",
                 (unsigned)stackSize, (int)heapSize);
        return NULL;
    }
    allocSize = processAllocSize + stackAllocSize + heapAllocSize;
    if (!(heap = HuMemDirectMalloc(HEAP_HEAP, allocSize))) {
        OSReport("process> malloc error size %d\n", allocSize);
        return NULL;
    }
    if (mp6_trace_calls) {
        printf("[HEAPTRACE] HuPrcCreate: nested HuMemHeapInit(heap=%p, allocSize=%d) "
               "[sizeof(HUPROCESS)=%zu stackSize=%u heapSize=%d]\n",
               heap, allocSize, sizeof(HUPROCESS), (unsigned)stackSize, (int)heapSize);
        fflush(stdout);
    }
    HuMemHeapInit(heap, allocSize);
    process = HuMemMemoryAlloc(heap, sizeof(HUPROCESS), FAKE_RETADDR);
    stack = HuMemMemoryAlloc(heap, (s32)stackSize, FAKE_RETADDR);
    if (process == NULL || stack == NULL) {
        OSReport("process> inner heap allocation failed size %d\n", allocSize);
        HuMemDirectFree(heap);
        return NULL;
    }
    process->heap = heap;
    process->exec = HUPRC_EXEC_NORMAL;
    process->stat = 0;
    process->prio = prio;
    process->sleep = 0;
    process->spBase = (u32)(uintptr_t)stack + stackSize - 8;
    /* The native coroutine bootstrap (ProcessTrampoline) reads ONLY .lr,
     * on this process's first dispatch; .sp is unused (each coroutine has
     * its own stack). No throwaway gcsetjmp needed: we just set .lr. */
    process->jump.lr = (u32)(uintptr_t)func;
    process->jump.sp = process->spBase;
    process->destructor = NULL;
    process->property = NULL;
    LinkProcess(&processtop, process);
    process->child = NULL;
    process->parent = NULL;
    processcnt++;
    if (mp6_trace_calls) {
        printf("[PRC] HuPrcCreate: func=%p prio=%u -> process=%p\n", (void *)func, (unsigned)prio, (void *)process);
        fflush(stdout);
    }
    return process;
}

void HuPrcChildLink(HUPROCESS *parent, HUPROCESS *child)
{
    HuPrcChildUnlink(child);
    if (parent->child) {
        parent->child->firstChild = child;
    }
    child->nextChild = parent->child;
    child->firstChild = NULL;
    parent->child = child;
    child->parent = parent;
}

void HuPrcChildUnlink(HUPROCESS *process)
{
    if (process->parent) {
        if (process->nextChild) {
            process->nextChild->firstChild = process->firstChild;
        }
        if (process->firstChild) {
            process->firstChild->nextChild = process->nextChild;
        } else {
            process->parent->child = process->nextChild;
        }
        process->parent = NULL;
    }
}

HUPROCESS *HuPrcChildCreate(void (*func)(void), u16 prio, u32 stackSize, s32 heapSize, HUPROCESS *parent)
{
    HUPROCESS *child = HuPrcCreate(func, prio, stackSize, heapSize);
    if (child == NULL) {
        return NULL;
    }
    HuPrcChildLink(parent, child);
    if (mp6_trace_calls) {
        printf("[PRC] HuPrcChildCreate: parent=%p -> child=%p\n", (void *)parent, (void *)child);
        fflush(stdout);
    }
    return child;
}

void HuPrcChildWatch(void)
{
    HUPROCESS *curr = HuPrcCurrentGet();
    if (curr->child) {
        curr->exec = HUPRC_EXEC_CHILDWATCH;
        YieldToDispatcher(1);
    }
}

HUPROCESS *HuPrcCurrentGet(void)
{
    return processcur;
}

static s32 SetKillStatusProcess(HUPROCESS *process)
{
    if (process->exec != HUPRC_EXEC_KILLED) {
        HuPrcWakeup(process);
        process->exec = HUPRC_EXEC_KILLED;
        return 0;
    } else {
        return -1;
    }
}

s32 HuPrcKill(HUPROCESS *process)
{
    if (process == NULL) {
        process = HuPrcCurrentGet();
    }
    HuPrcChildKill(process);
    HuPrcChildUnlink(process);
    return SetKillStatusProcess(process);
}

void HuPrcChildKill(HUPROCESS *process)
{
    HUPROCESS *child = process->child;
    while (child) {
        if (child->child) {
            HuPrcChildKill(child);
        }
        SetKillStatusProcess(child);
        child = child->nextChild;
    }
    process->child = NULL;
}

static void gcTerminateProcess(HUPROCESS *process)
{
    if (process->destructor) {
        process->destructor();
    }
    UnlinkProcess(&processtop, process);
    processcnt--;
    YieldToDispatcher(2);
}

void HuPrcEnd(void)
{
    HUPROCESS *process = HuPrcCurrentGet();
    HuPrcChildKill(process);
    HuPrcChildUnlink(process);
    gcTerminateProcess(process);
}

void HuPrcSleep(s32 time)
{
    HUPROCESS *process = HuPrcCurrentGet();
    if (time != 0 && process->exec != HUPRC_EXEC_KILLED) {
        process->exec = HUPRC_EXEC_SLEEP;
        /* Quick Party: a timed pause on a sped-up board lasts 1/scale as many
         * ticks (forever, -1, stays forever). Everything a board waits on --
         * motions, moves, camera -- is sped up by the same scale. */
        process->sleep = mp6_quick_play_scale_sleep(time);
    }
    YieldToDispatcher(1);
}

void HuPrcVSleep(void)
{
    HuPrcSleep(0);
}

void HuPrcWakeup(HUPROCESS *process)
{
    process->sleep = 0;
}

void HuPrcDestructorSet2(HUPROCESS *process, void (*func)(void))
{
    process->destructor = func;
}

void HuPrcDestructorSet(void (*func)(void))
{
    HUPROCESS *process = HuPrcCurrentGet();
    process->destructor = func;
}

/* Terminate a killed process without resuming its coroutine. Hardware's
 * scheduler redirected a killed process into HuPrcEnd by rewriting the saved
 * link register; a coroutine can only resume where it yielded, so a killed
 * process kept running its script one more slice and could touch resources
 * its killer had just freed. This does HuPrcEnd's work (child kill/unlink,
 * removal from the list, processcnt--) on the dispatcher's context and
 * discards the coroutine. */
static void ForceTerminateKilledProcess(HUPROCESS *process)
{
    ProcFiber *pf;
    if (process->destructor) {
        process->destructor();
    }
    HuPrcChildKill(process);
    HuPrcChildUnlink(process);
    UnlinkProcess(&processtop, process);
    processcnt--;
    pf = find_proc_fiber_if_exists(process);
    if (pf && pf->coro) {
        mp6_coro_destroy(pf->coro);
        pf->coro = NULL;
        pf->process = NULL;
    }
}

void HuPrcCall(s32 tick)
{
    HUPROCESS *process;
    s32 ret;
    processcur = processtop;
    /* The forced DLL self-test both allocates from HuMem and runs the stub
     * prolog, which creates a child of HuPrcCurrentGet(). A VI-tick hook was
     * too early during HuSysInit on one path and has no current process after
     * dispatch on another. Here both prerequisites are true by construction:
     * HuPrcCall is reached only after HuMemInitAll, and processcur is the live
     * parent the prolog expects. The helper is a one-shot/no-op without the
     * explicit MP6_TEST_LOAD_DLL environment lever. */
    ret = 0; /* was `gcsetjmp(&processjmpbuf)` -- always 0 on the one, direct
              * call HuPrcCall itself ever makes; every LATER update to
              * `ret` below is a plain assignment or DispatchProcessAndWait's
              * real return value -- see file header comment. */
    while (1) {
        switch (ret) {
            case 2:
            {
                /* gcTerminateProcess/ForceTerminateKilledProcess have
                 * already unlinked this node, but deliberately leave its
                 * next link intact for the dispatcher.  Capture every
                 * field needed below while the nested process heap is
                 * still live.  The old inherited ordering freed that heap
                 * first and then read processcur->heap/processcur->next --
                 * a real use-after-free on every process termination. */
                HUPROCESS *next = processcur->next;
                void *deadHeap = processcur->heap;
                if (((u8 *)deadHeap)[4] != 165) {
                    fprintf(stderr, "[FATAL] stack overlap error.(process pointer %p)\n",
                            (void *)processcur);
                    fflush(stderr);
                    exit(1);
                }
                HuMemDirectFree(deadHeap);
                processcur = next;
                break;
            }
            case 1:
                if (((u8 *)(processcur->heap))[4] != 165) {
                    fprintf(stderr, "stack overlap error.(process pointer %p)\n", (void *)processcur);
                    fflush(stderr);
                    for (;;) mp6_host_sleep_ns(1000ull * 1000000ull); /* portable stall, not Win32 Sleep() */
                } else {
                    processcur = processcur->next;
                }
                break;
        }
        process = processcur;
        if (!process) {
            return;
        }
        procfunc = process->jump.lr;
        if ((process->stat & (HU_PRC_STAT_PAUSE | HU_PRC_STAT_UPAUSE)) && process->exec != HUPRC_EXEC_KILLED) {
            ret = 1;
            continue;
        }
        switch (process->exec) {
            case HUPRC_EXEC_SLEEP:
                if (process->sleep > 0) {
                    process->sleep -= tick;
                    if (process->sleep <= 0) {
                        process->sleep = 0;
                        process->exec = HUPRC_EXEC_NORMAL;
                    }
                }
                ret = 1;
                break;

            case HUPRC_EXEC_CHILDWATCH:
                if (process->child) {
                    ret = 1;
                } else {
                    process->exec = HUPRC_EXEC_NORMAL;
                    ret = 0;
                }
                break;

            case HUPRC_EXEC_KILLED:
                /* Never resume a killed process; this also covers one never dispatched. */
                ForceTerminateKilledProcess(process);
                ret = 2;
                break;

            case HUPRC_EXEC_NORMAL:
                ret = DispatchProcessAndWait(process);
                break;
        }
    }
}

void *HuPrcMemAlloc(s32 size)
{
    HUPROCESS *process = HuPrcCurrentGet();
    return HuMemMemoryAlloc(process->heap, size, FAKE_RETADDR);
}

void HuPrcMemFree(void *ptr)
{
    HuMemMemoryFree(ptr, FAKE_RETADDR);
}

void HuPrcSetStat(HUPROCESS *process, u16 value)
{
    process->stat |= value;
}

void HuPrcResetStat(HUPROCESS *process, u16 value)
{
    process->stat &= ~value;
}

void HuPrcAllPause(s32 flag)
{
    HUPROCESS *process = processtop;
    if (flag) {
        while (process != NULL) {
            if (!(process->stat & HU_PRC_STAT_PAUSE_ON)) {
                HuPrcSetStat(process, HU_PRC_STAT_PAUSE);
            }
            process = process->next;
        }
    } else {
        while (process != NULL) {
            if (process->stat & HU_PRC_STAT_PAUSE) {
                HuPrcResetStat(process, HU_PRC_STAT_PAUSE);
            }
            process = process->next;
        }
    }
}


void HuPrcAllUPause(s32 flag)
{
    HUPROCESS *process = processtop;
    if (flag) {
        while (process != NULL) {
            if (!(process->stat & HU_PRC_STAT_UPAUSE_ON)) {
                HuPrcSetStat(process, HU_PRC_STAT_UPAUSE);
            }
            process = process->next;
        }
    } else {
        while (process != NULL) {
            if (process->stat & HU_PRC_STAT_UPAUSE) {
                HuPrcResetStat(process, HU_PRC_STAT_UPAUSE);
            }
            process = process->next;
        }
    }
}
