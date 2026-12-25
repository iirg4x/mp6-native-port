#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_CAMERA_SEQUENCE_BSS(X)
#define MP6_STATE_M681DLL_CAMERA_SEQUENCE_DATA(X) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_camera_sequence_reset, MP6_STATE_M681DLL_CAMERA_SEQUENCE_BSS, MP6_STATE_M681DLL_CAMERA_SEQUENCE_DATA)
void mp6_state_m681DLL_camera_sequence_construct() {
}
void mp6_state_m681DLL_camera_sequence_destroy() {
}
