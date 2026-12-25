#include "mp6_rel_state.h"
#define MP6_STATE_M654DLL_SWITCH_PANEL_BSS(X)
#define MP6_STATE_M654DLL_SWITCH_PANEL_DATA(X) \
    X(lbl_1_data_498) \
    X(lbl_1_data_4C0) \
    X(lbl_1_data_4F4) \
    X(lbl_1_data_52C) \
    X(lbl_1_data_588) \
    X(lbl_1_data_5AC) \
    X(lbl_1_bss_C0) \
    X(lbl_1_bss_C4)
MP6_REL_RESET_DEFINE(mp6_state_m654DLL_switch_panel_reset, MP6_STATE_M654DLL_SWITCH_PANEL_BSS, MP6_STATE_M654DLL_SWITCH_PANEL_DATA)
void mp6_state_m654DLL_switch_panel_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_D4)
}
void mp6_state_m654DLL_switch_panel_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_D4)
}
