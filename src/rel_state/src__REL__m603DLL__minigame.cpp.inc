#include "mp6_rel_state.h"
#define MP6_STATE_M603DLL_MINIGAME_BSS(X)
#define MP6_STATE_M603DLL_MINIGAME_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m603DLL_minigame_reset, MP6_STATE_M603DLL_MINIGAME_BSS, MP6_STATE_M603DLL_MINIGAME_DATA)
void mp6_state_m603DLL_minigame_construct() {
}
void mp6_state_m603DLL_minigame_destroy() {
}
