#include "mp6_rel_state.h"
#define MP6_STATE_M652DLL_CAMERA_VIEW_BSS(X)
#define MP6_STATE_M652DLL_CAMERA_VIEW_DATA(X) \
    X(gameDuration) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m652DLL_camera_view_reset, MP6_STATE_M652DLL_CAMERA_VIEW_BSS, MP6_STATE_M652DLL_CAMERA_VIEW_DATA)
void mp6_state_m652DLL_camera_view_construct() {
}
void mp6_state_m652DLL_camera_view_destroy() {
}
