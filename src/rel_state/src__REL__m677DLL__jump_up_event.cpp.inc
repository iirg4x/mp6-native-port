#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_JUMP_UP_EVENT_BSS(X)
#define MP6_STATE_M677DLL_JUMP_UP_EVENT_DATA(X) \
    X(jointObjectNames)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_jump_up_event_reset, MP6_STATE_M677DLL_JUMP_UP_EVENT_BSS, MP6_STATE_M677DLL_JUMP_UP_EVENT_DATA)
void mp6_state_m677DLL_jump_up_event_construct() {
}
void mp6_state_m677DLL_jump_up_event_destroy() {
}
