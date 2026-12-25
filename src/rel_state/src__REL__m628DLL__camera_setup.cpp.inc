#include "mp6_rel_state.h"
#define MP6_STATE_M628DLL_CAMERA_SETUP_BSS(X)
#define MP6_STATE_M628DLL_CAMERA_SETUP_DATA(X) \
    X(lbl_1_data_86C) \
    X(lbl_1_data_878)
MP6_REL_RESET_DEFINE(mp6_state_m628DLL_camera_setup_reset, MP6_STATE_M628DLL_CAMERA_SETUP_BSS, MP6_STATE_M628DLL_CAMERA_SETUP_DATA)
void mp6_state_m628DLL_camera_setup_construct() {
}
void mp6_state_m628DLL_camera_setup_destroy() {
}
