#include "mp6_rel_state.h"
#define MP6_MIKEACT_ANGLE_BSS(X) \
    X(lbl_1_bss_C4) \
    X(lbl_1_bss_C0) \
    X(lbl_1_bss_BC) \
    X(lbl_1_bss_B8)
#define MP6_MIKEACT_ANGLE_DATA(X) \
    X(lbl_1_data_128) \
    X(lbl_1_data_148) \
    X(lbl_1_data_190) \
    X(lbl_1_data_1D8) \
    X(lbl_1_data_220) \
    X(lbl_1_data_25C) \
    X(lbl_1_data_2A0) \
    X(lbl_1_data_2E0) \
    X(lbl_1_data_310) \
    X(lbl_1_data_418) \
    X(lbl_1_data_42C) \
    X(lbl_1_data_438) \
    X(lbl_1_data_444)
MP6_REL_RESET_DEFINE(mp6_mikeact_angle_reset, MP6_MIKEACT_ANGLE_BSS, MP6_MIKEACT_ANGLE_DATA)

void mp6_mikeact_camera_reset(void);
void mp6_mikeact_ground_collision_reset(void);
void mp6_mikeact_interface_reset(void);
void mp6_mikeact_microphone_init_reset(void);
void mp6_mikeact_model_hook_setup_reset(void);
void mp6_mikeact_particle_effect_reset(void);
void mp6_mikeact_sequence_reset(void);
void mp6_mikeact_stage_collision_reset(void);
void mp6_mikeact_stage_setup_reset(void);
void mp6_mikeact_reset(void)
{
    mp6_mikeact_angle_reset();
    mp6_mikeact_camera_reset();
    mp6_mikeact_ground_collision_reset();
    mp6_mikeact_interface_reset();
    mp6_mikeact_microphone_init_reset();
    mp6_mikeact_model_hook_setup_reset();
    mp6_mikeact_particle_effect_reset();
    mp6_mikeact_sequence_reset();
    mp6_mikeact_stage_collision_reset();
    mp6_mikeact_stage_setup_reset();
}
