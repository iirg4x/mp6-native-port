#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_RANDOM_BSS(X)
#define MP6_STATE_FRAMEWORK_RANDOM_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_framework_random_reset, MP6_STATE_FRAMEWORK_RANDOM_BSS, MP6_STATE_FRAMEWORK_RANDOM_DATA)
void mp6_state_framework_random_construct() {
    MP6_REL_OBJECT_CONSTRUCT(randomGenerator)
}
void mp6_state_framework_random_destroy() {
    MP6_REL_OBJECT_DESTROY(randomGenerator)
}
