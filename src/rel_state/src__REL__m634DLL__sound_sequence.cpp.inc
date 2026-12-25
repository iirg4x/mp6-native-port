#include "mp6_rel_state.h"
#define MP6_STATE_M634DLL_SOUND_SEQUENCE_BSS(X)
#define MP6_STATE_M634DLL_SOUND_SEQUENCE_DATA(X) \
    X(lbl_1_data_888) \
    X(lbl_1_data_8C8) \
    X(lbl_1_bss_78)
MP6_REL_RESET_DEFINE(mp6_state_m634DLL_sound_sequence_reset, MP6_STATE_M634DLL_SOUND_SEQUENCE_BSS, MP6_STATE_M634DLL_SOUND_SEQUENCE_DATA)
void mp6_state_m634DLL_sound_sequence_construct() {
}
void mp6_state_m634DLL_sound_sequence_destroy() {
}
