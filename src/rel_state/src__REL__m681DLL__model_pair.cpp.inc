#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_MODEL_PAIR_BSS(X)
#define MP6_STATE_M681DLL_MODEL_PAIR_DATA(X) \
    X(timeLimit) \
    X(gravity) \
    X(lbl_1_data_25C)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_model_pair_reset, MP6_STATE_M681DLL_MODEL_PAIR_BSS, MP6_STATE_M681DLL_MODEL_PAIR_DATA)
void mp6_state_m681DLL_model_pair_construct() {
}
void mp6_state_m681DLL_model_pair_destroy() {
}
