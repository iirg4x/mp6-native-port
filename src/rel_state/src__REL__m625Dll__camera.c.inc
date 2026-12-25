#include "mp6_rel_state.h"
#define MP6_M625_CAMERA_BSS(X)
#define MP6_M625_CAMERA_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_50) \
    X(lbl_1_data_74) \
    X(lbl_1_data_BC)
MP6_REL_RESET_DEFINE(mp6_m625_camera_reset, MP6_M625_CAMERA_BSS, MP6_M625_CAMERA_DATA)

void mp6_m625_stage_reset(void);
void mp6_m625_player_reset(void);
void mp6_m625_falling_objects_reset(void);
void mp6_m625_sequence_reset(void);
void mp6_m625_score_box_reset(void);
void mp6_m625_reset(void)
{
    mp6_m625_camera_reset();
    mp6_m625_stage_reset();
    mp6_m625_player_reset();
    mp6_m625_falling_objects_reset();
    mp6_m625_sequence_reset();
    mp6_m625_score_box_reset();
}
