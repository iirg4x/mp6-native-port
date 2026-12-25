#include "mp6_rel_state.h"
#define MP6_STATE_M622DLL_MAIN_BSS(X)
#define MP6_STATE_M622DLL_MAIN_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m622DLL_main_reset, MP6_STATE_M622DLL_MAIN_BSS, MP6_STATE_M622DLL_MAIN_DATA)
void mp6_state_m622DLL_main_construct() {
}
void mp6_state_m622DLL_main_destroy() {
}
