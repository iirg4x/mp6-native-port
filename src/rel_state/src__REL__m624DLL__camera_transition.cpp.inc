#include "mp6_rel_state.h"
#define MP6_STATE_M624DLL_CAMERA_TRANSITION_BSS(X)
#define MP6_STATE_M624DLL_CAMERA_TRANSITION_DATA(X) \
    X(timeLimit) \
    X(gravity) \
    X(shakeFrames)
MP6_REL_RESET_DEFINE(mp6_state_m624DLL_camera_transition_reset, MP6_STATE_M624DLL_CAMERA_TRANSITION_BSS, MP6_STATE_M624DLL_CAMERA_TRANSITION_DATA)
void mp6_state_m624DLL_camera_transition_construct() {
}
void mp6_state_m624DLL_camera_transition_destroy() {
}
