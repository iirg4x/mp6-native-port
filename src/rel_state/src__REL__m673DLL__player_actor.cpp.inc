#include "mp6_rel_state.h"
#define MP6_STATE_M673DLL_PLAYER_ACTOR_BSS(X)
#define MP6_STATE_M673DLL_PLAYER_ACTOR_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m673DLL_player_actor_reset, MP6_STATE_M673DLL_PLAYER_ACTOR_BSS, MP6_STATE_M673DLL_PLAYER_ACTOR_DATA)
void mp6_state_m673DLL_player_actor_construct() {
}
void mp6_state_m673DLL_player_actor_destroy() {
}
