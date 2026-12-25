#include "mp6_rel_state.h"
#define MP6_STATE_M611DLL_MOTION_CANDIDATES_BSS(X)
#define MP6_STATE_M611DLL_MOTION_CANDIDATES_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m611DLL_motion_candidates_reset, MP6_STATE_M611DLL_MOTION_CANDIDATES_BSS, MP6_STATE_M611DLL_MOTION_CANDIDATES_DATA)
void mp6_state_m611DLL_motion_candidates_construct() {
}
void mp6_state_m611DLL_motion_candidates_destroy() {
}
