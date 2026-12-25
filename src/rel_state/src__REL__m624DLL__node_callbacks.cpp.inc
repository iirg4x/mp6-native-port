#include "mp6_rel_state.h"
#define MP6_STATE_M624DLL_NODE_CALLBACKS_BSS(X) \
    X(lbl_1_bss_84)
#define MP6_STATE_M624DLL_NODE_CALLBACKS_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m624DLL_node_callbacks_reset, MP6_STATE_M624DLL_NODE_CALLBACKS_BSS, MP6_STATE_M624DLL_NODE_CALLBACKS_DATA)
void mp6_state_m624DLL_node_callbacks_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_7C)
}
void mp6_state_m624DLL_node_callbacks_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_7C)
}
