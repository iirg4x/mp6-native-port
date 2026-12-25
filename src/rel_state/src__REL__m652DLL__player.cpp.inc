#include "mp6_rel_state.h"
#define MP6_STATE_M652DLL_PLAYER_BSS(X) \
    X(lbl_1_bss_B8)
#define MP6_STATE_M652DLL_PLAYER_DATA(X) \
    X(gameDuration) \
    X(timeLimit) \
    X(gravity) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m652DLL_player_reset, MP6_STATE_M652DLL_PLAYER_BSS, MP6_STATE_M652DLL_PLAYER_DATA)
void mp6_state_m652DLL_player_construct() {
    MP6_REL_OBJECT_CONSTRUCT(sm_players)
}
void mp6_state_m652DLL_player_destroy() {
    MP6_REL_OBJECT_DESTROY(sm_players)
}
