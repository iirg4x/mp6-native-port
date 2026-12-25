#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_PLAYER_WORK_BSS(X) \
    X(playerFloorHeight)
#define MP6_STATE_M677DLL_PLAYER_WORK_DATA(X) \
    X(playerRopePositions)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_player_work_reset, MP6_STATE_M677DLL_PLAYER_WORK_BSS, MP6_STATE_M677DLL_PLAYER_WORK_DATA)
void mp6_state_m677DLL_player_work_construct() {
}
void mp6_state_m677DLL_player_work_destroy() {
}
