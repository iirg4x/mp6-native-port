/* Optional camera effects (depth of field, motion blur) at the end of each 3D
 * camera, before the game draws its sprites. See src/gx/scene_post.cpp. */
#ifndef MP6_SCENE_POST_H
#define MP6_SCENE_POST_H
#include "mp6_ambient_occlusion.h"
#ifdef __cplusplus
extern "C" {
#endif

int mp6_scene_post_active(void); /* depth of field or motion blur is on */
/* Each admitted real or interpolated frame. Also publishes the present-pass
 * settings (bloom, HDR) and whether EFB draws write motion vectors. */
void mp6_scene_post_begin_frame(void);
/* Camera end (real frames) and each effects marker of an interpolated frame.
 * noteMarker: a real frame, which records the replay boundary. */
void mp6_scene_post_apply(const Mp6AoView *view, int noteMarker);
/* Multiplies motion blur's reach for the frames drawn from now on: a frame's
 * motion vectors are measured from the frame drawn before it, and a caller
 * that shows frames in another order says how much of that is one shown step. */
void mp6_scene_post_motion_scale(float scale);
/* 1 when this camera's depth of field will read the depth buffer at its end:
 * the translucent surfaces it draws are then given a depth of their own
 * (include/mp6_dof_surface_draw.h). */
int mp6_scene_post_reads_depth(const Mp6AoView *view);
void mp6_dof_surface_depth(int camera, int enabled); /* hsfdraw adaptation */
void mp6_fi_note_post(const Mp6AoView *view); /* as mp6_fi_note_ao, for the effects */
void mp6_scene_post_shutdown(void); /* before Aurora/device teardown */

#ifdef __cplusplus
}
#endif
#endif
