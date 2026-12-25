#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_MODEL_RESOURCE_BSS(X)
#define MP6_STATE_M681DLL_MODEL_RESOURCE_DATA(X) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_model_resource_reset, MP6_STATE_M681DLL_MODEL_RESOURCE_BSS, MP6_STATE_M681DLL_MODEL_RESOURCE_DATA)
void mp6_state_m681DLL_model_resource_construct() {
}
void mp6_state_m681DLL_model_resource_destroy() {
}
