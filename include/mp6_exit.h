/* MP6 native port -- the port's own exit work.
 *
 * On Android a process is not ours to tear down with exit(): exit() runs
 * every loaded library's static destructors, the vendor graphics libraries'
 * included, while the platform's own UI render thread (hwui) is still
 * drawing the activity window through them. On a Mali tablet that render
 * thread then faulted inside the gralloc mapper whose tables exit() had
 * just destroyed (Surface::queueBuffer -> Gralloc5Mapper::setDataspace).
 *
 * So exit work the port needs (reports, the scene read-ahead record)
 * registers with mp6_at_exit(), and the Android clean shutdown runs that
 * list itself, flushes files and the memory card, then ends with _exit().
 * Everywhere else mp6_at_exit is atexit and exit() stays the exit. */
#ifndef MP6_EXIT_H
#define MP6_EXIT_H

#include <stdlib.h>

#ifdef __ANDROID__
#ifdef __cplusplus
extern "C" {
#endif
/* Registers fn to run at the clean shutdown (last registered runs first),
 * and with atexit for any other exit() path. */
int mp6_at_exit(void (*fn)(void));
/* Runs the registered work once, newest first. */
void mp6_exit_work_run(void);
#ifdef __cplusplus
}
#endif
#else
#define mp6_at_exit(fn) atexit(fn)
#endif

#endif
