#ifndef MP6_BOARD_H
#define MP6_BOARD_H

/* Port additions to the board engine (src/os/board_runtime.c, board window
 * text). */

#include "mp6_build.h"
#include "dolphin.h"
#include "game/board/window.h"

#ifdef __cplusplus
extern "C" {
#endif


#if MP6_INPUT_SCRIPTS
/* Host-only observability for the real shared board camera path.  These calls
 * do not mutate game state; they make the W01 smoke gate prove sustained
 * object execution and a genuine camera-layer draw after setup. */
void mp6_board_runtime_reset(s32 boardNo);
void mp6_board_runtime_tick(void);
void mp6_board_runtime_draw(void);
#else
#define mp6_board_runtime_reset(boardNo) ((void)0)
#define mp6_board_runtime_tick() ((void)0)
#define mp6_board_runtime_draw() ((void)0)
#endif


/* Borrowed text must remain alive until the board window finishes. Separate
 * native pointers from the u32 archive-message IDs, including queued windows. */
void mp6_board_window_insert_text(s16 window, const char *text, int slot);
void mp6_board_window_top_insert_text(const char *text, int slot);

#ifdef __cplusplus
}
#endif

#endif
