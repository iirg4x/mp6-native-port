#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_CATEGORY_SPHERE_BSS(X) \
    X(registeredValues)
#define MP6_STATE_FRAMEWORK_CATEGORY_SPHERE_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_framework_category_sphere_reset, MP6_STATE_FRAMEWORK_CATEGORY_SPHERE_BSS, MP6_STATE_FRAMEWORK_CATEGORY_SPHERE_DATA)
void mp6_state_framework_category_sphere_construct() {
}
void mp6_state_framework_category_sphere_destroy() {
}
