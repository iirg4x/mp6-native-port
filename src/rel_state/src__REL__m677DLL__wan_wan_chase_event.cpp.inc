#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_WAN_WAN_CHASE_EVENT_BSS(X)
#define MP6_STATE_M677DLL_WAN_WAN_CHASE_EVENT_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_wan_wan_chase_event_reset, MP6_STATE_M677DLL_WAN_WAN_CHASE_EVENT_BSS, MP6_STATE_M677DLL_WAN_WAN_CHASE_EVENT_DATA)
void mp6_state_m677DLL_wan_wan_chase_event_construct() {
    MP6_REL_OBJECT_CONSTRUCT(firstChaseLoopRoute)
    MP6_REL_OBJECT_CONSTRUCT(secondChaseLoopRoute)
}
void mp6_state_m677DLL_wan_wan_chase_event_destroy() {
    MP6_REL_OBJECT_DESTROY(secondChaseLoopRoute)
    MP6_REL_OBJECT_DESTROY(firstChaseLoopRoute)
}
