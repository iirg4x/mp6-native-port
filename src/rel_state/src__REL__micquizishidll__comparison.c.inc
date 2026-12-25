#include "mp6_rel_state.h"
#define MP6_MICQUIZISHI_COMPARISON_BSS(X) \
    X(lbl_1_bss_1768) \
    X(lbl_1_bss_1764) \
    X(lbl_1_bss_1760) \
    X(lbl_1_bss_175C) \
    X(lbl_1_bss_1758) \
    X(lbl_1_bss_1754) \
    X(lbl_1_bss_1752) \
    X(lbl_1_bss_1750) \
    X(lbl_1_bss_1720) \
    X(lbl_1_bss_1668) \
    X(lbl_1_bss_15B0) \
    X(lbl_1_bss_15A8) \
    X(lbl_1_bss_15A4) \
    X(lbl_1_bss_15A0) \
    X(lbl_1_bss_159C) \
    X(lbl_1_bss_159A) \
    X(lbl_1_bss_1598)
#define MP6_MICQUIZISHI_COMPARISON_DATA(X) \
    X(lbl_1_data_14A8) \
    X(lbl_1_data_14C4) \
    X(lbl_1_data_14F4) \
    X(lbl_1_data_150C) \
    X(lbl_1_data_1528) \
    X(lbl_1_data_1584) \
    X(lbl_1_data_15CC) \
    X(lbl_1_data_1608)
MP6_REL_RESET_DEFINE(mp6_micquizishi_comparison_reset, MP6_MICQUIZISHI_COMPARISON_BSS, MP6_MICQUIZISHI_COMPARISON_DATA)

void mp6_micquizishi_count_reset(void);
void mp6_micquizishi_count_second_reset(void);
void mp6_micquizishi_cube_reset(void);
void mp6_micquizishi_hint_scene_reset(void);
void mp6_micquizishi_main_reset(void);
void mp6_micquizishi_memory_reset(void);
void mp6_micquizishi_quiz_mix_reset(void);
void mp6_micquizishi_selection_process_reset(void);
void mp6_micquizishi_selection_scene_reset(void);
void mp6_micquizishi_comparison_moving_reset(void);
void mp6_micquizishi_tutorial_reset(void);
void mp6_micquizishi_reset(void)
{
    mp6_micquizishi_comparison_reset();
    mp6_micquizishi_count_reset();
    mp6_micquizishi_count_second_reset();
    mp6_micquizishi_cube_reset();
    mp6_micquizishi_hint_scene_reset();
    mp6_micquizishi_main_reset();
    mp6_micquizishi_memory_reset();
    mp6_micquizishi_quiz_mix_reset();
    mp6_micquizishi_selection_process_reset();
    mp6_micquizishi_selection_scene_reset();
    mp6_micquizishi_comparison_moving_reset();
    mp6_micquizishi_tutorial_reset();
}
