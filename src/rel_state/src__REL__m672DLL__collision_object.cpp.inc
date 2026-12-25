#include "mp6_rel_state.h"
#define MP6_STATE_M672DLL_COLLISION_OBJECT_BSS(X)
#define MP6_STATE_M672DLL_COLLISION_OBJECT_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m672DLL_collision_object_reset, MP6_STATE_M672DLL_COLLISION_OBJECT_BSS, MP6_STATE_M672DLL_COLLISION_OBJECT_DATA)
void mp6_state_m672DLL_collision_object_construct() {
    MP6_REL_OBJECT_CONSTRUCT(collisionShapes)
}
void mp6_state_m672DLL_collision_object_destroy() {
    MP6_REL_OBJECT_DESTROY(collisionShapes)
}
