#include "mp6_rel_state.h"
#define MP6_STATE_M634DLL_TEXTURE_CONTROLLER_BSS(X)
#define MP6_STATE_M634DLL_TEXTURE_CONTROLLER_DATA(X) \
    X(lbl_1_data_478) \
    X(lbl_1_bss_40)
MP6_REL_RESET_DEFINE(mp6_state_m634DLL_texture_controller_reset, MP6_STATE_M634DLL_TEXTURE_CONTROLLER_BSS, MP6_STATE_M634DLL_TEXTURE_CONTROLLER_DATA)
void mp6_state_m634DLL_texture_controller_construct() {
}
void mp6_state_m634DLL_texture_controller_destroy() {
}
