#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_CAMERA_BSS(X) \
    X(lbl_1_bss_90)
#define MP6_STATE_M655DLL_CAMERA_DATA(X) \
    X(timeLimit)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_camera_reset, MP6_STATE_M655DLL_CAMERA_BSS, MP6_STATE_M655DLL_CAMERA_DATA)
void mp6_state_m655DLL_camera_construct() {
}
void mp6_state_m655DLL_camera_destroy() {
}
