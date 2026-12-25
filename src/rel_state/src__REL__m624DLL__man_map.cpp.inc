#include "mp6_rel_state.h"
#define MP6_STATE_M624DLL_MAN_MAP_BSS(X)
#define MP6_STATE_M624DLL_MAN_MAP_DATA(X) \
    X(timeLimit) \
    X(gravity) \
    X(lbl_1_data_51C) \
    X(lbl_1_data_5BC) \
    X(lbl_1_data_5F8) \
    X(lbl_1_data_610)
MP6_REL_RESET_DEFINE(mp6_state_m624DLL_man_map_reset, MP6_STATE_M624DLL_MAN_MAP_BSS, MP6_STATE_M624DLL_MAN_MAP_DATA)
void mp6_state_m624DLL_man_map_construct() {
}
void mp6_state_m624DLL_man_map_destroy() {
}
