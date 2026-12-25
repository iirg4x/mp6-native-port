#include "mp6_rel_state.h"
#define MP6_STATE_M673DLL_COLLISION_SHAPES_BSS(X)
#define MP6_STATE_M673DLL_COLLISION_SHAPES_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m673DLL_collision_shapes_reset, MP6_STATE_M673DLL_COLLISION_SHAPES_BSS, MP6_STATE_M673DLL_COLLISION_SHAPES_DATA)
void mp6_state_m673DLL_collision_shapes_construct() {
    MP6_REL_OBJECT_CONSTRUCT(collisionShapes)
}
void mp6_state_m673DLL_collision_shapes_destroy() {
    MP6_REL_OBJECT_DESTROY(collisionShapes)
}
