#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_SEQUENCE_BSS(X)
#define MP6_STATE_M655DLL_SEQUENCE_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB) \
    X(timeLimit)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_sequence_reset, MP6_STATE_M655DLL_SEQUENCE_BSS, MP6_STATE_M655DLL_SEQUENCE_DATA)
void mp6_state_m655DLL_sequence_construct() {
}
void mp6_state_m655DLL_sequence_destroy() {
}
