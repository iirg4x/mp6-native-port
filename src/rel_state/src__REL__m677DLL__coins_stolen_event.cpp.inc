#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_COINS_STOLEN_EVENT_BSS(X)
#define MP6_STATE_M677DLL_COINS_STOLEN_EVENT_DATA(X) \
    X(runnerDestinations) \
    X(lbl_1_data_A78)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_coins_stolen_event_reset, MP6_STATE_M677DLL_COINS_STOLEN_EVENT_BSS, MP6_STATE_M677DLL_COINS_STOLEN_EVENT_DATA)
void mp6_state_m677DLL_coins_stolen_event_construct() {
}
void mp6_state_m677DLL_coins_stolen_event_destroy() {
}
