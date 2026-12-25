#include "mp6_rel_state.h"
#define MP6_STATE_M604DLL_SCORE_DISPLAY_BSS(X)
#define MP6_STATE_M604DLL_SCORE_DISPLAY_DATA(X) \
    X(lbl_1_data_850) \
    X(lbl_1_data_88C) \
    X(lbl_1_data_898)
MP6_REL_RESET_DEFINE(mp6_state_m604DLL_score_display_reset, MP6_STATE_M604DLL_SCORE_DISPLAY_BSS, MP6_STATE_M604DLL_SCORE_DISPLAY_DATA)
void mp6_state_m604DLL_score_display_construct() {
}
void mp6_state_m604DLL_score_display_destroy() {
}
