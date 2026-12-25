#include "mp6_rel_state.h"
#define MP6_STATE_M653DLL_CAR_BSS(X) \
    X(lbl_1_bss_28)
#define MP6_STATE_M653DLL_CAR_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m653DLL_car_reset, MP6_STATE_M653DLL_CAR_BSS, MP6_STATE_M653DLL_CAR_DATA)
void mp6_state_m653DLL_car_construct() {
}
void mp6_state_m653DLL_car_destroy() {
}
