#include "mp6_rel_state.h"
#define MP6_STATE_M639DLL_LINE_OBJECT_BSS(X)
#define MP6_STATE_M639DLL_LINE_OBJECT_DATA(X) \
    X(timeLimit) \
    X(closingTime) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m639DLL_line_object_reset, MP6_STATE_M639DLL_LINE_OBJECT_BSS, MP6_STATE_M639DLL_LINE_OBJECT_DATA)
void mp6_state_m639DLL_line_object_construct() {
}
void mp6_state_m639DLL_line_object_destroy() {
}
