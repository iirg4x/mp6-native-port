#include "mp6_rel_state.h"
#define MP6_STATE_M639DLL_MAN_MAP_BSS(X)
#define MP6_STATE_M639DLL_MAN_MAP_DATA(X) \
    X(timeLimit) \
    X(closingTime) \
    X(gravity) \
    X(mp6WideStrip) \
    X(mp6WideHeadland)
MP6_REL_RESET_DEFINE(mp6_state_m639DLL_man_map_reset, MP6_STATE_M639DLL_MAN_MAP_BSS, MP6_STATE_M639DLL_MAN_MAP_DATA)
void mp6_state_m639DLL_man_map_construct() {
}
void mp6_state_m639DLL_man_map_destroy() {
}
