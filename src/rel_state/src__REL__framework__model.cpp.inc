#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_MODEL_BSS(X) \
    X(defaultAttributeA) \
    X(defaultAttributesB)
#define MP6_STATE_FRAMEWORK_MODEL_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_framework_model_reset, MP6_STATE_FRAMEWORK_MODEL_BSS, MP6_STATE_FRAMEWORK_MODEL_DATA)
void mp6_state_framework_model_construct() {
}
void mp6_state_framework_model_destroy() {
}
