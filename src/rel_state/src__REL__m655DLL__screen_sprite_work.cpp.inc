#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_SCREEN_SPRITE_WORK_BSS(X) \
    X(lbl_1_bss_14)
#define MP6_STATE_M655DLL_SCREEN_SPRITE_WORK_DATA(X) \
    X(timeLimit) \
    X(lbl_1_bss_8)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_screen_sprite_work_reset, MP6_STATE_M655DLL_SCREEN_SPRITE_WORK_BSS, MP6_STATE_M655DLL_SCREEN_SPRITE_WORK_DATA)
void mp6_state_m655DLL_screen_sprite_work_construct() {
}
void mp6_state_m655DLL_screen_sprite_work_destroy() {
}
