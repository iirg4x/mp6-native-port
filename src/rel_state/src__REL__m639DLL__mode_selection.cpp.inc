#include "mp6_rel_state.h"
#define MP6_STATE_M639DLL_MODE_SELECTION_BSS(X)
#define MP6_STATE_M639DLL_MODE_SELECTION_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m639DLL_mode_selection_reset, MP6_STATE_M639DLL_MODE_SELECTION_BSS, MP6_STATE_M639DLL_MODE_SELECTION_DATA)
void mp6_state_m639DLL_mode_selection_construct() {
}
void mp6_state_m639DLL_mode_selection_destroy() {
}
