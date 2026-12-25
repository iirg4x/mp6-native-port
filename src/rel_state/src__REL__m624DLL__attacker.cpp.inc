#include "mp6_rel_state.h"
#define MP6_STATE_M624DLL_ATTACKER_BSS(X)
#define MP6_STATE_M624DLL_ATTACKER_DATA(X) \
    X(timeLimit) \
    X(gravity) \
    X(startPosition) \
    X(shakeFrames)
MP6_REL_RESET_DEFINE(mp6_state_m624DLL_attacker_reset, MP6_STATE_M624DLL_ATTACKER_BSS, MP6_STATE_M624DLL_ATTACKER_DATA)
void mp6_state_m624DLL_attacker_construct() {
}
void mp6_state_m624DLL_attacker_destroy() {
}
