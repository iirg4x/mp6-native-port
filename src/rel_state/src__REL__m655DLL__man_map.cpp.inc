#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_MAN_MAP_BSS(X)
#define MP6_STATE_M655DLL_MAN_MAP_DATA(X) \
    X(timeLimit)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_man_map_reset, MP6_STATE_M655DLL_MAN_MAP_BSS, MP6_STATE_M655DLL_MAN_MAP_DATA)
void mp6_state_m655DLL_man_map_construct() {
}
void mp6_state_m655DLL_man_map_destroy() {
}
