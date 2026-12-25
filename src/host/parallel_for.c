#include "parallel_for.h"
#include "host.h"

#include <stdatomic.h>

#include "mp6_host_section.h"

/* One caller at a time a pool. There are two: the game thread's, and the one
 * the frame thread takes with mp6_parallel_for_own_pool(), so that building
 * frames and recording the next tick never wait for each other's jobs. */
typedef struct {
    Mp6Sem work, done;
    int workers; /* -1 = pool not created yet */
    Mp6ParallelJob job;
    void *context;
    int count;
    _Atomic int next;
} Pool;

static Pool g_pools[2] = {{.workers = -1}, {.workers = -1}};
static _Thread_local int t_pool;

void mp6_parallel_for_own_pool(void)
{
    t_pool = 1;
}

static void run_jobs(Pool *pool)
{
    int i;
    while ((i = atomic_fetch_add(&pool->next, 1)) < pool->count) pool->job(i, pool->context);
}

static void worker_main(void *arg)
{
    Pool *pool = arg;
    mp6_host_thread_name("mp6-pool");
    for (;;) {
        mp6_host_sem_wait(&pool->work);
        run_jobs(pool);
        mp6_host_sem_post(&pool->done);
    }
}

void mp6_parallel_for_while(int count, Mp6ParallelJob fn, void *ctx,
                            void (*local)(void *), void *local_context)
{
    Pool *pool = &g_pools[t_pool];
    int i;
    if (count < 2) {
        if (local) local(local_context);
        if (count == 1) fn(0, ctx);
        return;
    }
    if (pool->workers < 0) {
        int want = mp6_host_cpu_count() - 1;
        pool->workers = 0;
        if (want > 7) want = 7;
        if (want > 0 && mp6_host_sem_init(&pool->work) && mp6_host_sem_init(&pool->done)) {
            for (i = 0; i < want; i++) {
                if (mp6_host_thread_start(worker_main, pool) == 0) pool->workers++;
            }
        }
    }
    /* Reserve a job for the caller only when it has no separate work. */
    const int available = count - (local == NULL);
    const int wake = pool->workers < available ? pool->workers : available;
    pool->job = fn;
    pool->context = ctx;
    pool->count = count;
    atomic_store(&pool->next, 0);
    for (i = 0; i < wake; i++) mp6_host_sem_post(&pool->work);
    if (local) local(local_context);
    run_jobs(pool);
    for (i = 0; i < wake; i++) mp6_host_sem_wait(&pool->done);
}

void mp6_parallel_for(int count, Mp6ParallelJob fn, void *ctx)
{
    mp6_parallel_for_while(count, fn, ctx, NULL, NULL);
}
