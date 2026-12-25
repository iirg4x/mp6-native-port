#ifndef MP6_MINIGAME_H
#define MP6_MINIGAME_H
#ifdef __cplusplus
extern "C" {
#endif
/* MgSeq's winners at fade-out (game/charman.c): posts `mg.result` with each
 * player's character and closing motion, for tools/minigame_result_sweep.py.
 * `decided` is 0 when no winner was set. */
void mp6_mg_result_report(int decided, const short *winnerCharNo);
#ifdef __cplusplus
}
#endif
#endif
