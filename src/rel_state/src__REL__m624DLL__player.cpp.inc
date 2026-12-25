#include "mp6_rel_state.h"
#define MP6_STATE_M624DLL_PLAYER_BSS(X) \
    X(lbl_1_bss_A4)
#define MP6_STATE_M624DLL_PLAYER_DATA(X) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m624DLL_player_reset, MP6_STATE_M624DLL_PLAYER_BSS, MP6_STATE_M624DLL_PLAYER_DATA)
void mp6_state_m624DLL_player_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_9C)
}
void mp6_state_m624DLL_player_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_9C)
}
