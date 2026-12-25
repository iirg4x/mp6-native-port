#include "mp6_rel_state.h"
#define MP6_STATE_M654DLL_SPRITE_DRAW_BSS(X)
#define MP6_STATE_M654DLL_SPRITE_DRAW_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m654DLL_sprite_draw_reset, MP6_STATE_M654DLL_SPRITE_DRAW_BSS, MP6_STATE_M654DLL_SPRITE_DRAW_DATA)
void mp6_state_m654DLL_sprite_draw_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_A8)
}
void mp6_state_m654DLL_sprite_draw_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_A8)
}
