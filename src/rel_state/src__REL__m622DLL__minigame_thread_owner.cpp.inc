#include "mp6_rel_state.h"
#define MP6_STATE_M622DLL_MINIGAME_THREAD_OWNER_BSS(X)
#define MP6_STATE_M622DLL_MINIGAME_THREAD_OWNER_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m622DLL_minigame_thread_owner_reset, MP6_STATE_M622DLL_MINIGAME_THREAD_OWNER_BSS, MP6_STATE_M622DLL_MINIGAME_THREAD_OWNER_DATA)
void mp6_state_m622DLL_minigame_thread_owner_construct() {
}
void mp6_state_m622DLL_minigame_thread_owner_destroy() {
}
