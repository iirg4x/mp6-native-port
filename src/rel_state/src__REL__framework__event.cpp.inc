#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_EVENT_BSS(X) \
    X(active_event_owner)
#define MP6_STATE_FRAMEWORK_EVENT_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_framework_event_reset, MP6_STATE_FRAMEWORK_EVENT_BSS, MP6_STATE_FRAMEWORK_EVENT_DATA)
void mp6_state_framework_event_construct() {
}
void mp6_state_framework_event_destroy() {
}
