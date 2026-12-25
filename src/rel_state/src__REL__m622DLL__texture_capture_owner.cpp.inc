#include "mp6_rel_state.h"
#define MP6_STATE_M622DLL_TEXTURE_CAPTURE_OWNER_BSS(X) \
    X(lbl_1_bss_F8) \
    X(lbl_1_bss_FC)
#define MP6_STATE_M622DLL_TEXTURE_CAPTURE_OWNER_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m622DLL_texture_capture_owner_reset, MP6_STATE_M622DLL_TEXTURE_CAPTURE_OWNER_BSS, MP6_STATE_M622DLL_TEXTURE_CAPTURE_OWNER_DATA)
void mp6_state_m622DLL_texture_capture_owner_construct() {
}
void mp6_state_m622DLL_texture_capture_owner_destroy() {
}
