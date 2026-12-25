#include "mp6_rel_state.h"
#define MP6_STATE_M603DLL_DRAW_NODE_BSS(X) \
    X(lbl_1_bss_D4)
#define MP6_STATE_M603DLL_DRAW_NODE_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(lbl_1_bss_D8) \
    X(lbl_1_bss_264) \
    X(lbl_1_bss_3F0) \
    X(lbl_1_data_550) \
    X(lbl_1_data_5F4)
MP6_REL_RESET_DEFINE(mp6_state_m603DLL_draw_node_reset, MP6_STATE_M603DLL_DRAW_NODE_BSS, MP6_STATE_M603DLL_DRAW_NODE_DATA)
void mp6_state_m603DLL_draw_node_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_588)
}
void mp6_state_m603DLL_draw_node_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_588)
}
