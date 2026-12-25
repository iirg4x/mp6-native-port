#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_HEAP_BSS(X) \
    X(g_memman)
#define MP6_STATE_FRAMEWORK_HEAP_DATA(X) \
    X(heapSettings)
MP6_REL_RESET_DEFINE(mp6_state_framework_heap_reset, MP6_STATE_FRAMEWORK_HEAP_BSS, MP6_STATE_FRAMEWORK_HEAP_DATA)
void mp6_state_framework_heap_construct() {
}
void mp6_state_framework_heap_destroy() {
}
