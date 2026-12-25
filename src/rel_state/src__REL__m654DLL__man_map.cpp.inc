#include "mp6_rel_state.h"
#define MP6_STATE_M654DLL_MAN_MAP_BSS(X)
#define MP6_STATE_M654DLL_MAN_MAP_DATA(X) \
    X(lbl_1_bss_50) \
    X(lbl_1_bss_54) \
    X(lbl_1_data_118)
MP6_REL_RESET_DEFINE(mp6_state_m654DLL_man_map_reset, MP6_STATE_M654DLL_MAN_MAP_BSS, MP6_STATE_M654DLL_MAN_MAP_DATA)
void mp6_state_m654DLL_man_map_construct() {
}
void mp6_state_m654DLL_man_map_destroy() {
}
