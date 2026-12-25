/* Arena-backed coroutines, the default on every platform. Game code stores
 * addresses of stack locals in u32 fields, so process stacks must be below
 * 4 GB, which Win32 fibers can't guarantee. Every stack here comes from a fixed
 * low reservation. Windows commits the stacks one slot at a time.
 *
 * minicoro (vendored as minicoro.h, v0.2.0, MIT) with MCO_USE_ASM takes a
 * caller-provided stack and saves the Win32 TIB stack bounds on each switch,
 * so SEH and the crash handler's stack walk work on coroutine stacks. Its
 * allocator hook puts each mco_coro and its stack in one pool slot. Only the
 * three mp6_coro_* primitives live here; the scheduler is shared. Compiled
 * out with -DMP6_CORO_FIBERS (host_win32.c's fibers instead). No windows.h, so
 * Android uses it too. */
#ifndef MP6_CORO_FIBERS

#include "host.h"

/* minicoro backend selection (must precede the include):
 *   MCO_USE_ASM  -- the caller-provided-stack context switch. On Windows
 *                   x86_64 minicoro DEFAULTS to fibers (which self-allocate
 *                   an OS stack -- exactly what we are replacing); forcing
 *                   ASM is what makes the stack come from our pool.
 * The default allocator/logging stay as-is; we override the allocator per
 * coroutine via mco_desc (below) so nothing here ever calls malloc for a
 * stack, and correct usage produces no MCO_LOG output. */
#ifdef __EMSCRIPTEN__
/* wasm has no stack-switching asm: minicoro's emscripten fiber backend
 * (requires -sASYNCIFY). Each coroutine also needs an asyncify buffer for
 * its saved wasm call stack; it lives in the same pool slot (the slot is
 * widened for it in mp6_coro_layout.h). The same size is used for the main
 * context's buffer, which saves GameMain's whole frame chain on every
 * switch into a process; overflowing it traps as `unreachable`. */
#define MCO_ASYNCFY_STACK_SIZE (256 * 1024)
#else
#define MCO_USE_ASM
#endif
#define MINICORO_IMPL
#include "minicoro.h"

#include "mp6_build.h"
#include "mp6_heap_scale.h" /* MP6_ARENA_* -- the pool base must clear the arena */
#include "mp6_coro_layout.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include "mp6_exit.h"

/* Keep in lockstep with process_native.c's own limits (verified equal):
 * the scheduler caps concurrent processes at MP6_MAX_PROC_FIBERS=128 and
 * sizes each fiber stack at MP6_FIBER_STACK_SIZE=1 MB. Matching both here
 * means this backend introduces NO new cap and NO smaller stack than the
 * fiber backend had -- zero behavior change (an overflow here would have
 * been an overflow there too). */
/* One pool slot holds minicoro's whole per-coroutine block (mco_coro +
 * context + 1 KB storage + the stack + alignment). 64 KB of header room
 * over the 1 MB stack is ~40x minicoro's actual ~1.5 KB overhead -- the
 * exact fit is asserted per create() below, so this generous constant can
 * never silently under-size a slot. */

/* The pool's base is fixed rather than first-fit, which made it depend on the
 * arena's size (Expanded heaps moved it to 0xB0000000). Coroutine stacks hold
 * absolute pointers into themselves and can't be relocated, so savestates
 * refuse a different pool base; pinning it above the largest arena lets states
 * load across heap scales. The asserts keep that true. Constants are in
 * mp6_coro_layout.h. */
_Static_assert(MP6_CORO_POOL_BASE >= MP6_ARENA_LOW_BASE + MP6_ARENA_EXPANDED_BYTES,
               "the coroutine pool must start above the largest game arena");
_Static_assert((unsigned long long)MP6_CORO_POOL_BASE +
                   (unsigned long long)MP6_CORO_POOL_SIZE <= 0x100000000ull,
               "the coroutine pool must end below 4GB");

/* host.h's opaque Mp6Coro, defined here for the arena backend (the fiber
 * backend has its own definition -- only one is ever compiled). A fixed
 * static array indexed by pool slot: no malloc, and a stable identity
 * process_native.c can hold across dispatches. */
struct Mp6Coro {
    mco_coro *co;         /* minicoro coroutine (lives in this slot's pool block) */
    void    (*fn)(void *); /* entry passed by process_native.c (ProcessTrampoline) */
    void     *arg;
    int       slot;       /* pool slot index, -1 when free */
};

static uint8_t   *g_pool;                        /* base of the low-4GB coro pool */
static int        g_poolInit;
static Mp6Coro    g_wrappers[MP6_CORO_MAX_SLOTS];
static int16_t    g_freeList[MP6_CORO_MAX_SLOTS]; /* stack of free slot indices */
static int        g_freeTop;                      /* # free slots available */
#if defined(__EMSCRIPTEN__) || defined(_WIN32)
static uint8_t *mp6_coro_slot_memory(int slot)
{
#ifdef _WIN32
    uint8_t *mem = (uint8_t *)mp6_host_win32_coro_slot(slot);
#else
    /* Web: allocate each slot on first use (wasm memory never shrinks, Safari
     * kills pages near 1.4 GB, the full pool is 168 MB and a board peaks at 16
     * coroutines). Slots are reused lowest-first. The slot table is host state.
     * Dev builds reserve the first MP6_WEB_CORO_FIXED_SLOTS at startup so
     * savestates find those stacks at the same addresses; a state needing more is
     * refused at capture. */
    uint8_t *mem = (uint8_t *)mp6_host_web_coro_slot(slot);
#endif
    if (!mem) {
        fprintf(stderr, "[FATAL] coro_arena: could not allocate coroutine slot %d (%zu bytes)\n",
                slot, (size_t)MP6_CORO_SLOT_SIZE);
        fflush(stderr);
        exit(1);
    }
    return mem;
}
#else
static uint8_t *mp6_coro_slot_memory(int slot)
{
    return g_pool + (size_t)slot * (size_t)MP6_CORO_SLOT_SIZE;
}
#endif


static void mp6_coro_pool_init(void)
{
    int i;
#ifdef __EMSCRIPTEN__ /* the web build allocates slots on first use (mp6_coro_slot_memory) */
    g_pool = (uint8_t *)mp6_host_web_coro_pool();
#else
#ifdef _WIN32
    g_pool = (uint8_t *)mp6_host_win32_coro_pool();
#else
    g_pool = (uint8_t *)mp6_host_arena_reserve(MP6_CORO_POOL_BASE, MP6_CORO_POOL_SIZE);
#endif
    if (!g_pool) {
        fprintf(stderr, "[FATAL] coro_arena: could not reserve a %zu-byte low-4GB coroutine stack pool\n",
                (size_t)MP6_CORO_POOL_SIZE);
        fflush(stderr);
        exit(1);
    }
    /* Defense in depth: the host seam already rejects this, but coroutine
     * stacks must never be published unless every byte is representable by
     * the original u32 ABI. */
    if (!mp6_host_range_below_4gb(g_pool, MP6_CORO_POOL_SIZE)) {
        fprintf(stderr,
                "[FATAL] coro_arena: coroutine stack pool at %p (+%zu bytes) is NOT entirely below 4GB "
                "-- HuPrc process stacks must be <4GB (process-stack locals escape into u32 fields). "
                "No low candidate base was free.\n",
                (void *)g_pool, (size_t)MP6_CORO_POOL_SIZE);
        fflush(stderr);
        exit(1);
    }
#endif
    /* Fill the free-list so pop() hands out 0,1,2,... in order -- matches
     * the fiber table's slot-0-first growth, purely for reasoning parity;
     * slot choice is never observable. */
    for (i = 0; i < MP6_CORO_MAX_SLOTS; i++) {
        g_freeList[i] = (int16_t)(MP6_CORO_MAX_SLOTS - 1 - i);
    }
    g_freeTop = MP6_CORO_MAX_SLOTS;
    g_poolInit = 1;
}

/* minicoro allocator hooks: alloc returns this coroutine's pre-reserved
 * pool slot (passed as allocator_data); dealloc is a no-op -- the slot is
 * returned to the free-list by mp6_coro_destroy, the one place that knows
 * the slot index. */
static void *mp6_coro_slot_alloc(size_t size, void *slot_mem)
{
    (void)size; /* fit asserted in mp6_coro_create before mco_create runs */
    return slot_mem;
}

static void mp6_coro_slot_dealloc(void *ptr, size_t size, void *slot_mem)
{
    (void)ptr;
    (void)size;
    (void)slot_mem;
}

/* minicoro entry (signature void(mco_coro*)) -> the seam's void(*)(void*).
 * Never returns: process_native.c's ProcessTrampoline FATALs if a game
 * process function ever plain-returns, and the normal path leaves via
 * mp6_coro_switch(NULL)=mco_yield (the coroutine stays SUSPENDED, later
 * torn down by mp6_coro_destroy from the dispatcher). */
static void mp6_coro_entry(mco_coro *co)
{
    Mp6Coro *w = (Mp6Coro *)mco_get_user_data(co);
    w->fn(w->arg);
}

Mp6Coro *mp6_coro_create(void (*fn)(void *), void *arg, void *stack, size_t stack_size)
{
    Mp6Coro *w;
    mco_desc desc;
    mco_result res;
    int slot;

    (void)stack; /* arena backend: the stack comes from the low-4GB pool,
                  * not caller storage (process_native.c passes NULL). */

    if (!g_poolInit) {
        mp6_coro_pool_init();
    }
    if (g_freeTop <= 0) {
        /* Backstop only: process_native.c's own MP6_MAX_PROC_FIBERS=128 cap
         * fires first (same number), so this preserves -- not tightens --
         * that existing concurrency limit. */
        fprintf(stderr, "[FATAL] coro_arena: too many concurrent HuPrc coroutines (max %d)\n",
                MP6_CORO_MAX_SLOTS);
        fflush(stderr);
        exit(1);
    }
    slot = g_freeList[--g_freeTop];

    desc = mco_desc_init(mp6_coro_entry, stack_size ? stack_size : MP6_CORO_STACK_SIZE);
    desc.alloc_cb = mp6_coro_slot_alloc;
    desc.dealloc_cb = mp6_coro_slot_dealloc;
    desc.allocator_data = mp6_coro_slot_memory(slot);

    w = &g_wrappers[slot];
    w->fn = fn;
    w->arg = arg;
    w->slot = slot;
    w->co = NULL;
    desc.user_data = w;

    if (desc.coro_size > MP6_CORO_SLOT_SIZE) {
        fprintf(stderr, "[FATAL] coro_arena: minicoro block %zu bytes exceeds slot %zu (stack_size=%zu) "
                        "-- widen MP6_CORO_SLOT_SIZE\n",
                (size_t)desc.coro_size, (size_t)MP6_CORO_SLOT_SIZE, (size_t)stack_size);
        fflush(stderr);
        exit(1);
    }

    res = mco_create(&w->co, &desc);
    if (res != MCO_SUCCESS || !w->co) {
        /* Mirrors the fiber backend's fatal-on-create contract (host.h): on
         * this platform mp6_coro_create never returns NULL. */
        fprintf(stderr, "[FATAL] coro_arena: mco_create failed (%s)\n", mco_result_description(res));
        fflush(stderr);
        exit(1);
    }

    return w;
}

void mp6_coro_switch(Mp6Coro *to)
{
    if (to) {
        /* Dispatcher side: run `to` until it yields back. minicoro records
         * the current running coroutine (NULL on the main/dispatcher thread)
         * as `to`'s resumer, so the matching mco_yield below returns here --
         * the automatic equivalent of the fiber backend's saved-dispatcher
         * nesting (process_native.c never nests dispatch, but this is
         * correct if it ever did). */
        mco_resume(to->co);
    } else {
        /* Process side (YieldToDispatcher): yield straight back to whoever
         * resumed this coroutine. Full stack state is preserved; the next
         * mp6_coro_switch(this) resumes exactly here. */
        mco_yield(mco_running());
    }
}

void mp6_coro_destroy(Mp6Coro *c)
{
    if (!c) {
        return;
    }
    /* Both call sites (process_native.c) destroy only a SUSPENDED
     * coroutine from the dispatcher context, never the running one -- same
     * rule the fiber backend's DeleteFiber had; mco_destroy enforces it. */
    if (c->co) {
        mco_destroy(c->co);
        c->co = NULL;
    }
    if (c->slot >= 0 && c->slot < MP6_CORO_MAX_SLOTS) {
        g_freeList[g_freeTop++] = (int16_t)c->slot;
        c->slot = -1;
    }
}

/* Savestate accessors. Suspended processes' stacks are the port's only
 * resumable execution state; whole slots are captured (mco_coro header and
 * stack), which is simple, correct and only a few MB before compression. */
void *mp6_coro_pool_base(void) { return g_pool; }
#ifdef __EMSCRIPTEN__
size_t mp6_coro_pool_size(void) { return (size_t)MP6_WEB_CORO_FIXED_SLOTS * MP6_CORO_SLOT_SIZE; }
#else
size_t mp6_coro_pool_size(void) { return MP6_CORO_POOL_SIZE; }
#endif
size_t mp6_coro_slot_size(void) { return MP6_CORO_SLOT_SIZE; }
int mp6_coro_slot_count(void) { return MP6_CORO_MAX_SLOTS; }

/* A slot is live iff its wrapper still owns it (slot index self-consistent)
 * AND minicoro still has a coroutine there -- exactly the pair
 * mp6_coro_destroy() clears together above, so this can never report a
 * destroyed slot as live. */
int mp6_coro_slot_in_use(int slot)
{
    if (!g_poolInit || slot < 0 || slot >= MP6_CORO_MAX_SLOTS) {
        return 0;
    }
    return g_wrappers[slot].slot == slot && g_wrappers[slot].co != NULL;
}

void *mp6_coro_slot_addr(int slot)
{
    if (!g_poolInit || slot < 0 || slot >= MP6_CORO_MAX_SLOTS) {
        return NULL;
    }
#ifdef __EMSCRIPTEN__
    /* Fixed-pool slots have their address whether in use here yet or not;
     * others are not at a reproducible address (capture refuses them). */
    return (g_pool && slot < MP6_WEB_CORO_FIXED_SLOTS) ? g_pool + (size_t)slot * MP6_CORO_SLOT_SIZE : NULL;
#else
    return g_pool + (size_t)slot * MP6_CORO_SLOT_SIZE;
#endif
}

#ifdef __EMSCRIPTEN__
/* Asyncify resumes a suspended fiber by calling again the exported function
 * at the bottom of its call stack, which the fiber's asyncify data names by
 * an id the JS runtime hands out in first-use order -- so another run can
 * give the same function a different id. The capture records what each id
 * meant in this captured static, and the restore makes the runtime use the
 * same ids again before any restored fiber resumes. */
static char g_rewindIds[512];

EM_JS(void, mp6_web_rewind_ids_get, (char *buf, int n), {
    const parts = [];
    for (const [id, f] of Asyncify.callStackIdToFunc) parts.push(id + ':' + f.name);
    stringToUTF8(parts.join(','), buf, n);
});

EM_JS(int, mp6_web_rewind_ids_apply, (const char *text), {
    const byName = new Map();
    for (const f of Asyncify.funcWrappers.keys()) byName.set(f.name, f);
    const idToFunc = new Map(), funcToId = new Map();
    let next = 0;
    for (const part of UTF8ToString(text).split(',')) {
        if (!part) continue;
        const [id, name] = part.split(':');
        const f = byName.get(name);
        if (!f) { console.log('[SAVESTATE] no wasm export named ' + name + ' to resume fibers with'); return -1; }
        idToFunc.set(Number(id), f);
        funcToId.set(f, Number(id));
        next = Math.max(next, Number(id) + 1);
    }
    for (const f of Asyncify.callstackFuncToId.keys()) {
        if (!funcToId.has(f)) { idToFunc.set(next, f); funcToId.set(f, next); next++; }
    }
    Asyncify.callStackIdToFunc.clear();
    Asyncify.callstackFuncToId.clear();
    for (const [id, f] of idToFunc) { Asyncify.callStackIdToFunc.set(id, f); Asyncify.callstackFuncToId.set(f, id); }
    Asyncify.callStackId = next;
    return 0;
});

void mp6_coro_savestate_precapture(void)
{
    mp6_web_rewind_ids_get(g_rewindIds, (int)sizeof(g_rewindIds));
}

int mp6_coro_savestate_rehydrate(void)
{
    return mp6_web_rewind_ids_apply(g_rewindIds);
}
#else
void mp6_coro_savestate_precapture(void) {}
int mp6_coro_savestate_rehydrate(void) { return 0; }
#endif

#endif /* !MP6_CORO_FIBERS */
