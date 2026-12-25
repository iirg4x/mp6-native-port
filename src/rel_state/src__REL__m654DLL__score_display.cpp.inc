#include "mp6_rel_state.h"
#define MP6_STATE_M654DLL_SCORE_DISPLAY_BSS(X)
#define MP6_STATE_M654DLL_SCORE_DISPLAY_DATA(X) \
    X(lbl_1_bss_98) \
    X(lbl_1_bss_9C) \
    X(lbl_1_bss_A0) \
    X(lbl_1_bss_A4)
MP6_REL_RESET_DEFINE(mp6_state_m654DLL_score_display_reset, MP6_STATE_M654DLL_SCORE_DISPLAY_BSS, MP6_STATE_M654DLL_SCORE_DISPLAY_DATA)
void mp6_state_m654DLL_score_display_construct() {
}
void mp6_state_m654DLL_score_display_destroy() {
}
