#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_MOTION_OBJECT_BSS(X)
#define MP6_STATE_M681DLL_MOTION_OBJECT_DATA(X) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_motion_object_reset, MP6_STATE_M681DLL_MOTION_OBJECT_BSS, MP6_STATE_M681DLL_MOTION_OBJECT_DATA)
void mp6_state_m681DLL_motion_object_construct() {
}
void mp6_state_m681DLL_motion_object_destroy() {
}
