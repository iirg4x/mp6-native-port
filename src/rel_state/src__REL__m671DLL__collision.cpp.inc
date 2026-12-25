#include "mp6_rel_state.h"
#define MP6_STATE_M671DLL_COLLISION_BSS(X)
#define MP6_STATE_M671DLL_COLLISION_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m671DLL_collision_reset, MP6_STATE_M671DLL_COLLISION_BSS, MP6_STATE_M671DLL_COLLISION_DATA)
void mp6_state_m671DLL_collision_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_C)
}
void mp6_state_m671DLL_collision_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_C)
}
