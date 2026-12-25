#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_PITFALL_EVENT_BSS(X)
#define MP6_STATE_M677DLL_PITFALL_EVENT_DATA(X) \
    X(jointObjectNames) \
    X(pitfallFloorHeight)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_pitfall_event_reset, MP6_STATE_M677DLL_PITFALL_EVENT_BSS, MP6_STATE_M677DLL_PITFALL_EVENT_DATA)
void mp6_state_m677DLL_pitfall_event_construct() {
}
void mp6_state_m677DLL_pitfall_event_destroy() {
}
