#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_MESSAGE_SEQUENCE_WINDOW_BSS(X) \
    X(blockedPadMask)
#define MP6_STATE_M677DLL_MESSAGE_SEQUENCE_WINDOW_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_message_sequence_window_reset, MP6_STATE_M677DLL_MESSAGE_SEQUENCE_WINDOW_BSS, MP6_STATE_M677DLL_MESSAGE_SEQUENCE_WINDOW_DATA)
void mp6_state_m677DLL_message_sequence_window_construct() {
}
void mp6_state_m677DLL_message_sequence_window_destroy() {
}
