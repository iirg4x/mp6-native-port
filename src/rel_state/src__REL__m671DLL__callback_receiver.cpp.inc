#include "mp6_rel_state.h"
#define MP6_STATE_M671DLL_CALLBACK_RECEIVER_BSS(X)
#define MP6_STATE_M671DLL_CALLBACK_RECEIVER_DATA(X) \
    X(gravityAcceleration) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m671DLL_callback_receiver_reset, MP6_STATE_M671DLL_CALLBACK_RECEIVER_BSS, MP6_STATE_M671DLL_CALLBACK_RECEIVER_DATA)
void mp6_state_m671DLL_callback_receiver_construct() {
}
void mp6_state_m671DLL_callback_receiver_destroy() {
}
