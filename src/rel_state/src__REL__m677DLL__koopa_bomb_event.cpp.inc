#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_KOOPA_BOMB_EVENT_BSS(X)
#define MP6_STATE_M677DLL_KOOPA_BOMB_EVENT_DATA(X) \
    X(motions) \
    X(initialPosition) \
    X(destination)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_koopa_bomb_event_reset, MP6_STATE_M677DLL_KOOPA_BOMB_EVENT_BSS, MP6_STATE_M677DLL_KOOPA_BOMB_EVENT_DATA)
void mp6_state_m677DLL_koopa_bomb_event_construct() {
}
void mp6_state_m677DLL_koopa_bomb_event_destroy() {
}
