#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_EVENT_TABLE_BSS(X)
#define MP6_STATE_M677DLL_EVENT_TABLE_DATA(X) \
    X(current_event)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_event_table_reset, MP6_STATE_M677DLL_EVENT_TABLE_BSS, MP6_STATE_M677DLL_EVENT_TABLE_DATA)
void mp6_state_m677DLL_event_table_construct() {
}
void mp6_state_m677DLL_event_table_destroy() {
}
