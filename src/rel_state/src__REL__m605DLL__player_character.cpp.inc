#include "mp6_rel_state.h"
#define MP6_STATE_M605DLL_PLAYER_CHARACTER_BSS(X)
#define MP6_STATE_M605DLL_PLAYER_CHARACTER_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m605DLL_player_character_reset, MP6_STATE_M605DLL_PLAYER_CHARACTER_BSS, MP6_STATE_M605DLL_PLAYER_CHARACTER_DATA)
void mp6_state_m605DLL_player_character_construct() {
}
void mp6_state_m605DLL_player_character_destroy() {
}
