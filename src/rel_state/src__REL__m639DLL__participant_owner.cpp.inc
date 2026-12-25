#include "mp6_rel_state.h"
#define MP6_STATE_M639DLL_PARTICIPANT_OWNER_BSS(X)
#define MP6_STATE_M639DLL_PARTICIPANT_OWNER_DATA(X) \
    X(timeLimit) \
    X(closingTime) \
    X(gravity) \
    X(lbl_1_bss_84)
MP6_REL_RESET_DEFINE(mp6_state_m639DLL_participant_owner_reset, MP6_STATE_M639DLL_PARTICIPANT_OWNER_BSS, MP6_STATE_M639DLL_PARTICIPANT_OWNER_DATA)
void mp6_state_m639DLL_participant_owner_construct() {
}
void mp6_state_m639DLL_participant_owner_destroy() {
}
