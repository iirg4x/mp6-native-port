#include "mp6_rel_state.h"
#define MP6_STATE_M605DLL_FALLING_ROCK_BSS(X) \
    X(lbl_1_bss_50) \
    X(lbl_1_bss_54) \
    X(lbl_1_bss_58)
#define MP6_STATE_M605DLL_FALLING_ROCK_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m605DLL_falling_rock_reset, MP6_STATE_M605DLL_FALLING_ROCK_BSS, MP6_STATE_M605DLL_FALLING_ROCK_DATA)
void mp6_state_m605DLL_falling_rock_construct() {
}
void mp6_state_m605DLL_falling_rock_destroy() {
}
