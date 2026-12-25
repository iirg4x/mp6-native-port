#include "mp6_rel_state.h"
#define MP6_STATE_M648DLL_ANIMATION_OWNERS_BSS(X)
#define MP6_STATE_M648DLL_ANIMATION_OWNERS_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m648DLL_animation_owners_reset, MP6_STATE_M648DLL_ANIMATION_OWNERS_BSS, MP6_STATE_M648DLL_ANIMATION_OWNERS_DATA)
void mp6_state_m648DLL_animation_owners_construct() {
    MP6_REL_OBJECT_CONSTRUCT(animationSetupCallbacks)
    MP6_REL_OBJECT_CONSTRUCT(animationCallbacks)
}
void mp6_state_m648DLL_animation_owners_destroy() {
    MP6_REL_OBJECT_DESTROY(animationCallbacks)
    MP6_REL_OBJECT_DESTROY(animationSetupCallbacks)
}
