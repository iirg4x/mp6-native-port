#ifndef MP6_PARALLEL_FOR_H
#define MP6_PARALLEL_FOR_H

typedef void (*Mp6ParallelJob)(int index, void *context);

/* Called synchronously from the game thread. Jobs operate on independent
 * ranges and must not submit nested jobs. The caller also processes work. */
void mp6_parallel_for(int count, Mp6ParallelJob job, void *context);
/* The calling thread uses a pool of its own from now on (the frame thread). */
void mp6_parallel_for_own_pool(void);

/* Run caller work on the game thread while independent jobs can run in the
 * pool. Both kinds of work must finish before this returns. The caller work
 * must also work without pool threads and cannot submit nested jobs. */
void mp6_parallel_for_while(int count, Mp6ParallelJob job, void *context,
                            void (*local)(void *), void *local_context);

#endif
