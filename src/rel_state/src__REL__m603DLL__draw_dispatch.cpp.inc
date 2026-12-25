#include "mp6_rel_state.h"
#define MP6_STATE_M603DLL_DRAW_DISPATCH_BSS(X)
#define MP6_STATE_M603DLL_DRAW_DISPATCH_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m603DLL_draw_dispatch_reset, MP6_STATE_M603DLL_DRAW_DISPATCH_BSS, MP6_STATE_M603DLL_DRAW_DISPATCH_DATA)
void mp6_state_m603DLL_draw_dispatch_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_70)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_84)
}
void mp6_state_m603DLL_draw_dispatch_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_84)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_70)
}
