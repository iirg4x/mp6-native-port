/* Identity metadata for Unlocked FPS replay, which resubmits the real tick's
 * GX stream with rewritten matrices instead of calling Hu3DExec. Supplies what
 * the stream lacks: model generations, the active model/camera context, and
 * camera poses for cut detection. Host render state, carved out of
 * savestates. */
#ifndef MP6_FI_MODEL_H
#define MP6_FI_MODEL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A slot generation changes on every model/link/hook-model creation.  Pairing
 * keys include it, so a killed model and a new model reusing the same slot can
 * never inherit each other's matrix history. */
void mp6_fi_model_identity_new(int model_id);
uint32_t mp6_fi_model_generation(int model_id);
/* Invalidates host caches of immutable HSF allocation addresses, including
 * data shared by linked slots and addresses restored from a savestate. */
uint64_t mp6_fi_model_asset_epoch(void);

/* A live authored skinned mesh may smooth position across a sharp turn
 * while replay keeps the current basis. Reject stale model identities. */
int mp6_fi_model_skinned_turn(int model, uint32_t generation, unsigned object);

/* Hu3DExec brackets real draws with this context.  The GXLoadPosMtxImm bridge
 * consumes one ordinal for each matrix load and records
 * (camera, slot, generation, sub, ordinal) beside the retained FIFO stream. */
void mp6_fi_capture_context_reset(void);
void mp6_fi_capture_camera(int camera_id);
void mp6_fi_capture_model_begin(int model_id);
void mp6_fi_capture_model_end(void);
void mp6_fi_capture_auxiliary_begin(int model_id, int object_index);
void mp6_fi_capture_material_begin(int model_id, int object_index);
/* The mesh's depth-only copy for depth of field (mp6_dof_surface_draw.h). */
void mp6_fi_capture_surface_begin(int model_id, int object_index);
/* Validated authored object identity, shared by visible and private AO draws.
 * The one-shot hint labels only the next position load; it never opens a
 * model/camera context or changes the surrounding emission ordinal. */
int mp6_fi_object_index(int model_id, const void *object);
void mp6_fi_capture_object_matrix(int model_id, int object_index);
int mp6_fi_capture_context_next(int *camera_id, int *model_id,
                                uint32_t *generation, uint16_t *sub,
                                uint16_t *ordinal);

/* The open camera bracket, or -1.  Recorded on matrices that have no model
 * identity too, so the pairing diagnostics can tell an unidentified draw that
 * is still INSIDE a 3D camera (a layer hook -- it moves with a pan, so pinning
 * it to tick N is visible) from one outside every camera (sprites, wipes, the
 * shadow/reflect passes -- screen-space, so pinning it is not). */
int mp6_fi_capture_camera_id(void);
/* Root model of the immediate or restored deferred draw bracket, or -1. */
int mp6_fi_capture_root_model(void);

/* Deferred-draw identity. Translucent, NEAR, ALTBLEND, z-compare-off and
 * hook-func models are pushed to DrawObjData and emitted later in depth order
 * by Hu3DDrawPost, after the model bracket closed (two thirds of w01's
 * matrices). Without identity they freeze on interpolated frames during a pan.
 * So identity is reserved at push and reinstalled at emit:
 *   reset  Hu3DDrawPreInit, once per (camera, layer) batch
 *   push   each DrawObjIdx++ site: slot -> open model + push-order rank `sub`
 *   begin  Hu3DDrawPost, per draw object
 * `sub` ignores the depth sort; a model whose deferred set changes fails the
 * group check in frame_interp.c and snaps for one tick. */
void mp6_fi_capture_defer_reset(void);
void mp6_fi_capture_defer_push(int draw_obj_index);
void mp6_fi_capture_defer_begin(int draw_obj_index);

/* Layer-hook identity. Layer hooks (HuSprLayerHook, water and copy passes,
 * Hu3DZClear) draw inside a camera bracket without a model slot, and some emit
 * world-space matrices, so they need pairing too. They use pseudo-slots above
 * HU3D_MODEL_MAX, generation-stamped by hook function, so a new hook in the
 * same slot starts fresh. Closed with mp6_fi_capture_model_end(). */
void mp6_fi_capture_layer_hook_begin(int hook_slot, const void *hook_fn);

/* Rotate the real-tick camera snapshots after the real present.  A matrix pair
 * is eligible only when its camera stayed live and position, target, and up
 * all remained below their cut thresholds. */
void mp6_fi_model_snapshot(void);
int mp6_fi_model_camera_stable(int camera_id);
/* The view matrices (Hu3DCameraSet's MTXLookAt) camera_id drew the last two
 * sealed ticks with, newest first. 0 unless both exist and the camera did not
 * cut between them (mp6_fi_model_camera_stable). */
int mp6_fi_model_camera_views(int camera_id, float cur[3][4], float prev[3][4]);

/* Drop camera history and invalidate every live slot generation after a
 * feature transition or savestate restore. */
void mp6_fi_model_reset(void);

/* Existing diagnostics retained for automated state-drift comparisons. */
void mp6_fi_model_animlog(long tick);

/* CPU-deformed vertex data (shape morphs, clusters, envelope skinning). These
 * models animate by rewriting their vertex/normal buffers in place every
 * tick, so their motion never reaches a matrix the replay could interpolate.
 * Hu3DExec reports each deformed HSF once its deformation is final; the
 * replay layer snapshots the listed buffers at the tick boundary and blends
 * consecutive ticks' contents for extra frames. Buffers are float arrays. */
typedef struct {
    void *data;
    uint32_t bytes;
} Mp6FiDeformed;
void mp6_fi_note_deformed(void *hsf);   /* HSF_DATA *, after its deformation */
int mp6_fi_deformed_list(const Mp6FiDeformed **out);
void mp6_fi_deformed_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* MP6_FI_MODEL_H */
