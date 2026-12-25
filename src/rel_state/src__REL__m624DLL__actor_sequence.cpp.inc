#include "mp6_rel_state.h"
#define MP6_STATE_M624DLL_ACTOR_SEQUENCE_BSS(X)
#define MP6_STATE_M624DLL_ACTOR_SEQUENCE_DATA(X) \
    X(timeLimit) \
    X(gravity) \
    X(circleCenter)
MP6_REL_RESET_DEFINE(mp6_state_m624DLL_actor_sequence_reset, MP6_STATE_M624DLL_ACTOR_SEQUENCE_BSS, MP6_STATE_M624DLL_ACTOR_SEQUENCE_DATA)
void mp6_state_m624DLL_actor_sequence_construct() {
}
void mp6_state_m624DLL_actor_sequence_destroy() {
}
