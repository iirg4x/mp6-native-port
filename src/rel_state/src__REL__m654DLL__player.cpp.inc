#include "mp6_rel_state.h"
#define MP6_STATE_M654DLL_PLAYER_BSS(X) \
    X(lbl_1_bss_8C)
#define MP6_STATE_M654DLL_PLAYER_DATA(X) \
    X(lbl_1_bss_60) \
    X(lbl_1_bss_64) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(lbl_1_data_220)
MP6_REL_RESET_DEFINE(mp6_state_m654DLL_player_reset, MP6_STATE_M654DLL_PLAYER_BSS, MP6_STATE_M654DLL_PLAYER_DATA)
void mp6_state_m654DLL_player_construct() {
    MP6_REL_OBJECT_CONSTRUCT(sm_players)
}
void mp6_state_m654DLL_player_destroy() {
    MP6_REL_OBJECT_DESTROY(sm_players)
}
