#include "mp6_rel_state.h"
#define MP6_MGMBINGO_BINGO_BSS(X) \
    X(lbl_1_bss_B00) \
    X(lbl_1_bss_AFC) \
    X(lbl_1_bss_AFA) \
    X(lbl_1_bss_AF8)
#define MP6_MGMBINGO_BINGO_DATA(X) \
    X(lbl_1_data_AC8) \
    X(lbl_1_data_ACC) \
    X(lbl_1_data_AD0) \
    X(lbl_1_data_AD4) \
    X(lbl_1_data_AD8)
MP6_REL_RESET_DEFINE(mp6_mgmbingo_bingo_reset, MP6_MGMBINGO_BINGO_BSS, MP6_MGMBINGO_BINGO_DATA)

void mp6_mgmbingo_movie_reset(void);
void mp6_mgmbingo_camera_reset(void);
void mp6_mgmbingo_window_reset(void);
void mp6_mgmbingo_board_reset(void);
void mp6_mgmbingo_player_reset(void);
void mp6_mgmbingo_model_reset(void);
void mp6_mgmbingo_reset(void)
{
    mp6_mgmbingo_bingo_reset();
    mp6_mgmbingo_movie_reset();
    mp6_mgmbingo_camera_reset();
    mp6_mgmbingo_window_reset();
    mp6_mgmbingo_board_reset();
    mp6_mgmbingo_player_reset();
    mp6_mgmbingo_model_reset();
}
