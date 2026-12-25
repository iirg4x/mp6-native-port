#include "mp6_rel_state.h"
#define MP6_M699_COLLISION_BSS(X) \
    X(lbl_1_bss_A68)
#define MP6_M699_COLLISION_DATA(X)
MP6_REL_RESET_DEFINE(mp6_m699_collision_reset, MP6_M699_COLLISION_BSS, MP6_M699_COLLISION_DATA)

void mp6_m699_m699effect_reset(void);
void mp6_m699_main_reset(void);
void mp6_m699_model_reset(void);
void mp6_m699_player_reset(void);
void mp6_m699_score_reset(void);
void mp6_m699_system_reset(void);
void mp6_m699_reset(void)
{
    mp6_m699_collision_reset();
    mp6_m699_m699effect_reset();
    mp6_m699_main_reset();
    mp6_m699_model_reset();
    mp6_m699_player_reset();
    mp6_m699_score_reset();
    mp6_m699_system_reset();
}
