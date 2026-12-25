#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_THREAD_BSS(X) \
    X(threadStackDebugEnabled) \
    X(activeThread)
#define MP6_STATE_FRAMEWORK_THREAD_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_framework_thread_reset, MP6_STATE_FRAMEWORK_THREAD_BSS, MP6_STATE_FRAMEWORK_THREAD_DATA)
void mp6_state_framework_thread_construct() {
}
void mp6_state_framework_thread_destroy() {
}
