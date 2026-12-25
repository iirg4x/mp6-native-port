#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_CHARACTER_MODEL_BSS(X) \
    X(lbl_1_bss_C0)
#define MP6_STATE_M681DLL_CHARACTER_MODEL_DATA(X) \
    X(timeLimit) \
    X(gravity) \
    X(lbl_1_data_534) \
    X(lbl_1_data_544)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_character_model_reset, MP6_STATE_M681DLL_CHARACTER_MODEL_BSS, MP6_STATE_M681DLL_CHARACTER_MODEL_DATA)
void mp6_state_m681DLL_character_model_construct() {
}
void mp6_state_m681DLL_character_model_destroy() {
}
