#include "mp6_rel_state.h"
#define MP6_STATE_M654DLL_CAMERA_BSS(X)
#define MP6_STATE_M654DLL_CAMERA_DATA(X) \
    X(lbl_1_bss_48) \
    X(lbl_1_bss_4C)
MP6_REL_RESET_DEFINE(mp6_state_m654DLL_camera_reset, MP6_STATE_M654DLL_CAMERA_BSS, MP6_STATE_M654DLL_CAMERA_DATA)
void mp6_state_m654DLL_camera_construct() {
}
void mp6_state_m654DLL_camera_destroy() {
}
