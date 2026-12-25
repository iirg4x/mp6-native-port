#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_LIST_OBJECT_BSS(X) \
    X(lastRequest)
#define MP6_STATE_FRAMEWORK_LIST_OBJECT_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_framework_list_object_reset, MP6_STATE_FRAMEWORK_LIST_OBJECT_BSS, MP6_STATE_FRAMEWORK_LIST_OBJECT_DATA)
void mp6_state_framework_list_object_construct() {
    MP6_REL_OBJECT_CONSTRUCT(requestObjects)
}
void mp6_state_framework_list_object_destroy() {
    MP6_REL_OBJECT_DESTROY(requestObjects)
}
