#include "mp6_rel_state.h"
#define MP6_STATE_M603DLL_UFO_BSS(X) \
    X(lbl_1_bss_A40)
#define MP6_STATE_M603DLL_UFO_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(lbl_1_bss_59C) \
    X(lbl_1_bss_728) \
    X(lbl_1_bss_8B4) \
    X(lbl_1_data_9A4) \
    X(lbl_1_data_9D4)
MP6_REL_RESET_DEFINE(mp6_state_m603DLL_ufo_reset, MP6_STATE_M603DLL_UFO_BSS, MP6_STATE_M603DLL_UFO_DATA)
void mp6_state_m603DLL_ufo_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_A50)
}
void mp6_state_m603DLL_ufo_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_A50)
}
