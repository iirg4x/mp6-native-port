/* True widescreen: the GX render target and the 3D cameras widen to the
 * window's aspect and 2D placement recentres; nothing is stretched at present.
 *
 * Accessors are computed on every call, so a live resize converges within a
 * tick and a 4:3 window reads back exactly the native constants (640, 1.0f,
 * 0.0f). mp6_widescreen_reapply() re-derives every registered model and
 * camera from its cached native baseline once per tick.
 *
 * Widescreen is view-only: nothing here may change gameplay positions.
 * Headless builds use the fixed-native definitions in src/null/shims_manual.c.
 * Shared by decomp patches and port code, so this header needs no decomp
 * types: model IDs are int16_t (the same type as HU3D_MODELID). */
#ifndef MP6_WIDESCREEN_H
#define MP6_WIDESCREEN_H

#include <math.h>
#include "mp6_build.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Set once before GameMain() from the setting. */
void mp6_widescreen_set_enabled(int enabled);
int mp6_widescreen_enabled(void);

/* GX render-target width: 640 when off, else 480 * window aspect rounded to
 * 16 px and clamped to [640, the GPU's maxTextureDimension2D]. */
int mp6_widescreen_render_width(void);

/* render_width() / 640: the one ratio used for camera aspect, board window
 * width and the 2D canvas, so they stay in lockstep. 1.0f when off. */
float mp6_widescreen_scale_factor(void);

/* Hu3DFbCopyExec for copies the game projects back with the live camera
 * (Hu3DFbCopyLayerSet, water): a native full-frame request is taken from the
 * whole wide viewport and scaled into the native-size texture. */
void mp6_widescreen_copy_view(int x, int y, int w, int h, int texFmt, int mipmapF, void *buf);

/* Extra margin per side in the native 576-wide HUD space. The sprite
 * projection is centred, so only explicit edge anchors use this. */
float mp6_widescreen_half_width_delta(void);

/* Defined in the game/init.c patch: sets RenderMode->fbWidth and reruns
 * VIConfigure so Aurora's logical/target framebuffer ratio stays 1:1. A no-op
 * when the width is unchanged, so it is called every tick. */
void mp6_widescreen_apply_render_width(int newFbWidth);

/* Before Hu3DModelKill: drops the model's registrations and snapshots. */
void mp6_widescreen_forget_model(int16_t modelId);

/* Widen an object's embedded-clip X travel about a parent-local pivot. */
void mp6_widescreen_motion_x(int16_t modelId, const char *objName, float pivotX);
void mp6_widescreen_motion_reapply(void);
void mp6_widescreen_motion_forget(int16_t modelId);

/* A world-projected native-pixel cutout, centred then clipped to the live
 * framebuffer. */
void mp6_widescreen_camera_cutout(int bits, float x, float y, float width, float height);

/* ---- Margin geometry ----
 * Most helpers below append faces to an object's own buffers (one display-list
 * re-bake at registration) and rewrite only their contents per tick. Appended
 * faces collapse to zero area at 4:3; native faces, UVs and collision are never
 * changed. Layouts are validated first and refused (logged with
 * MP6_WS_HSF_DIAG=1) rather than guessed. */

/* Repeat a rigid horizontal strip into the margins at native density.
 * period: the strip's repeat distance; nativeHalfView: the native camera's
 * half width at the strip. */
void mp6_widescreen_tile_x(int16_t modelId, float period, float nativeHalfView);
/* Also allow whole offscreen companions to omit raster draws. The source
 * and its links must share immutable, rigid geometry and primary motion. */
void mp6_widescreen_tile_x_culled(int16_t modelId, float period, float nativeHalfView);
struct Hu3DModel_s;
struct HsfObject_s;
struct HsfFace_s;
extern struct Hu3DModel_s *mp6_widescreen_tile_draw_model;
int mp6_widescreen_tile_draw_begin(struct Hu3DModel_s *model, float view[3][4],
                                   int camera);
void mp6_widescreen_tile_draw_end(void);
/* Scene opt-in for an authored model's immutable rigid position buffers. */
void mp6_widescreen_certify_rigid_positions(int16_t modelId);
enum {
    MP6_WS_RIGID_IMMUTABLE_MESH = 1u,
    MP6_WS_RIGID_RASTER_BOUNDS = 2u,
    MP6_WS_RIGID_MATERIAL_BOUNDS = 4u
};

/* Independently certify immutable RT geometry and conservative raster bounds.
 * Register only after all linked geometry replacements are complete. */
void mp6_widescreen_certify_rigid_model(int16_t modelId, unsigned capabilities);
int mp6_widescreen_native_batch(const struct HsfObject_s *object,
                                const struct HsfFace_s *first, int count);
uint64_t mp6_widescreen_rigid_rt_epoch(const struct Hu3DModel_s *model,
                                     const struct HsfObject_s *object);
int mp6_widescreen_rigid_raster_hidden(struct Hu3DModel_s *model,
                                     struct HsfObject_s *object,
                                     const float view[3][4], int camera);
int mp6_widescreen_rigid_material_hidden(struct Hu3DModel_s *model,
        struct HsfObject_s *object, const float view[3][4], int camera,
        const float projection[7], const float margin[2]);
void mp6_widescreen_tile_set_hsf_positions(struct Hu3DModel_s *model, struct HsfObject_s *object);
int mp6_widescreen_tile_mesh_hidden(struct Hu3DModel_s *model,
                                    struct HsfObject_s *object, float view[3][4], int wouldDraw);
/* Alternating mirrored copies of a finite canvas (bounds in model space). */
void mp6_widescreen_tile_mirror_x(int16_t modelId, float left, float right,
                                  float nativeHalfView);
void mp6_widescreen_tile_forget(int16_t modelId);
/* Continue an XY wall's outer sides, including flared sides. */
void mp6_widescreen_extend_wall_outer_sides(int16_t modelId, const char *objName,
                                           float centerX, float reach, int mirror);
/* Continue the brick wall below the outside corners of Daft Rafts. */
void mp6_widescreen_extend_rafts_cliff(int16_t modelId);
/* Terrain and wall continuation on one object (an object holds one extension). */
void mp6_widescreen_extend_box_outer_sides(int16_t modelId, const char *objName,
                                          float centerX, float reach, int mirror);
/* Widen an XY wall without extrapolating its depth: new strips keep each
 * endpoint's Y/Z and ST. */
void mp6_widescreen_extend_wall_edges(int16_t modelId, const char *objName,
                                      float centerX, float reach, int mirror);
/* Push a card's outermost planes along model X by min(reach*(k-1), limit)
 * (limit 0 = no cap). sides: -1 left, +1 right, 0 both. Moved corners follow
 * the face's texture gradient; tile=1 repeats a CLAMP card instead of
 * stretching its ends. */
void mp6_widescreen_extend_outer_x(int16_t modelId, const char *objName, int occurrence,
                                   int sides, float reach, float limit, int tile);
/* Give flower heads that only a wide view shows a copy of the best-fitting stem. */
void mp6_widescreen_add_stems(int16_t modelId, const char *stemName, const char *headName,
                              float headRadius);
/* Append a copy of a mesh reflected across local plane `axis` (0/1/2 = X/Y/Z). */
void mp6_widescreen_mirror_mesh(int16_t modelId, const char *objName, int occurrence,
                                int axis, float plane);
/* The same, also for meshes with triangle strips, across the mesh's own
 * outer plane on `axis` (side < 0 its minimum, > 0 its maximum), so the copy
 * meets the original edge to edge. */
void mp6_widescreen_mirror_mesh_at_bound(int16_t modelId, const char *objName, int occurrence,
                                         int axis, int side);
enum { MP6_WS_MARGIN_TERRAIN, MP6_WS_MARGIN_WALL, MP6_WS_MARGIN_RECT };
typedef struct {
    const char *object;
    int plane;
    int material; /* -1 selects the complete object. */
    float centerX, reach;
    int mirror;
} MP6WSStaticMargin;
/* For a freshly loaded, unlinked companion that draws only the margins. */
void mp6_widescreen_static_margins(int16_t modelId,
                                  const MP6WSStaticMargin *surfaces, int count);

/* A textured strip beyond a mesh's outer plane on `axis` (rectangular quad
 * edges only). Call before linking or animation setup. */
void mp6_widescreen_extend_edge(int16_t modelId, const char *objName, int axis, float boundary);
/* The same with an explicit reach per extra aspect unit (0 = mesh span). */
void mp6_widescreen_extend_edge_span(int16_t modelId, const char *objName, int axis,
                                    float boundary, float span);
/* Carry on the open far ends of QUAD strips that run along (dirX, dirZ) in the
 * mesh's own space, made of sections `period` long that stop part-way through
 * one, such as a panelled wall: up to `tiles` repeats, the first finishing
 * that section and the rest whole ones, `reach` per extra aspect unit
 * (period 0: repeats of the strip's last section). */
void mp6_widescreen_extend_strip_ends_period(int16_t modelId, const char *objName, int occurrence,
                                             float dirX, float dirZ, float reach, int tiles,
                                             float period);
/* Continue sloping QUAD walls past a plane, mirroring CLAMP art. */
void mp6_widescreen_extend_sloped_rim(int16_t modelId, const char *objName, int axis,
                                    float boundary);
/* The same for a slightly oblique end band, as native-density atlas tiles.
 * tolerance <= 1 local unit; reach 0 uses the native span. */
void mp6_widescreen_extend_tiled_sloped_rim(int16_t modelId, const char *objName,
                                           int axis, float boundary, float reach, float tolerance);
void mp6_widescreen_extend_tiled_sloped_rim_at(int16_t modelId, const char *objName,
                                              int occurrence, int axis, float boundary,
                                              float reach, float tolerance);
/* extend_tiled_sloped_rim whose tiles alternate mirrored, starting mirrored
 * at the boundary: a painted (non-atlas) band carries on with no seams. */
void mp6_widescreen_extend_mirror_tiled_rim(int16_t modelId, const char *objName,
                                            int axis, float boundary, float reach, float tolerance);
void mp6_widescreen_extend_tiled_rim_sides(int16_t modelId, const char *objName,
                                          float reach, float tolerance);
/* A full reflection of one XY quad at its left (-1) or right (+1) edge. */
void mp6_widescreen_extend_billboard_mirror(int16_t modelId, const char *objName, int side);
/* Grow the upper rails (at/above minHeight) of triangle-strip walls. */
void mp6_widescreen_extend_strip_rim(int16_t modelId, const char *objName,
                                   float minHeight, float reach);
/* Continue Endurance Alley's static course margins at model load. */
void mp6_widescreen_extend_alley(int16_t modelId, int section, int stop);
/* Retire the final sign once it is off screen for the celebration. */
void mp6_widescreen_alley_finish(int16_t modelId);
/* Continue the visible terrain and backdrop around Mount Duel's bracket. */
void mp6_widescreen_extend_mount(int16_t stageId, int16_t skyId);
/* A mirrored-texture rim outside a star-shaped TRI/QUAD floor. */
void mp6_widescreen_extend_floor(int16_t modelId, const char *objName, float y, float centerX, float centerZ);
/* Lay faces inside an authored box out `copies` more times `period` apart on X
 * (negative = left), for repeating scenery such as a crenellated wall. */
void mp6_widescreen_repeat_faces_x(int16_t modelId, const char *objName, const float boxMin[3],
                                   const float boxMax[3], float period, int copies);
/* The same faces laid out once per row-major 3x4 matrix (mesh space), for
 * scenery that does not repeat along a straight line: a fence that follows
 * the ground. */
void mp6_widescreen_repeat_faces_affine(int16_t modelId, const char *objName, const float boxMin[3],
                                        const float boxMax[3], const float (*mtx)[3][4], int copies);
/* Continue the brick walls up and toward the camera in Dizzy Rotisserie. */
void mp6_widescreen_extend_castle_walls(int16_t modelId);
/* Continue the night sky, animated sea and far shore in Light Breeze. */
void mp6_widescreen_extend_bay(int16_t sky, int16_t map);
/* Castaway Bay's sky panels end inside an ultrawide fly-in. */
void mp6_widescreen_extend_bay_horizon(int16_t modelId);
/* Continue the lawn, paths and house siding around Trap Ease Artist. */
void mp6_widescreen_extend_garden(int16_t modelId);
void mp6_widescreen_extend_floor_at(int16_t modelId, const char *objName, int occurrence,
                                      float y, float centerX, float centerZ, float reach);

/* Continue the bank artwork, water and finish backdrop of Wrasslin' Rapids. */
void mp6_widescreen_extend_rapids(int16_t cliff, int16_t firstBank, int16_t bend,
                                  int16_t river, int16_t finish);

/* Widen only up to maxScale times the native extent, cropping top and bottom
 * beyond that. */
static inline float mp6_widescreen_partial_cover_fov(float nativeFovDeg, float maxScale)
{
    float k = mp6_widescreen_scale_factor();
    if (maxScale < 1.0f || k <= maxScale) {
        return nativeFovDeg;
    }
    return (float)(2.0 * 57.29577951308232 *
                   atan(tan((double)nativeFovDeg * 0.008726646259971648) / (double)(k / maxScale)));
}

/* ---- Whole-model scaling (CLAMP backdrops, unrotated) ----
 * Scale a backdrop about its own visual centre (not its local origin) by k,
 * compensating the position. Registers the native baseline even while off so
 * a live toggle works; scale 1 is exactly native. */
void mp6_widescreen_extrude_model(int16_t modelId);
/* X/Y only: for backdrops with real depth, where Z growth hits the far plane. */
void mp6_widescreen_extrude_model_xy(int16_t modelId);
/* X/Z only: a flat ground plane keeps its height. */
void mp6_widescreen_extrude_model_xz(int16_t modelId);
/* X only, for a flat collage that must not zoom vertically. Needs an unrolled
 * camera so world X is screen X. */
void mp6_widescreen_extrude_model_horizontal(int16_t modelId);

/* Widen only disconnected pieces wholly outside a local-XZ radius (m668's
 * shoreline; the platform rings stay exact). */
void mp6_widescreen_extrude_outer_components(int16_t modelId, const char *objName, float radius);

/* Continue a rectangular QUAD surface at both X edges. mirror != 0 samples
 * inward for CLAMP art; 0 continues REPEAT UVs. */
void mp6_widescreen_extend_sides(int16_t modelId, const char *objName, int mirror);
/* Mirror an XY backdrop quad, or a stack of full-width quads, on its outer
 * perimeter. Needs coherent (non-atlas) UVs. */
void mp6_widescreen_extend_backdrop_frame(int16_t modelId, const char *objName);
/* extend_sides limited to one rectangular material of a mixed mesh. */
void mp6_widescreen_extend_material_sides(int16_t modelId, const char *objName,
                                         int material, int mirror);
/* Continue a terrain mesh's left/right perimeter (background only, not
 * collision). centerX is mesh-local. */
void mp6_widescreen_extend_terrain_sides(int16_t modelId, const char *objName,
                                        float centerX, int mirror);
/* Only the extreme X planes, not inner river or hole edges. */
void mp6_widescreen_extend_terrain_outer_sides(int16_t modelId, const char *objName,
                                              float centerX, float reach, int mirror);
void mp6_widescreen_extend_terrain_outer_sides_material(int16_t modelId,
                                                        const char *objName,
                                                        float centerX, float reach,
                                                        int mirror, int material);
/* Solid side panels on a vertical curved strip. */
void mp6_widescreen_extend_backdrop_strip(int16_t modelId, const char *objName, float reach);

/* Keep rocks and their lava rims rigid (the same X translation) while the
 * scenery around them widens. Ambiguous pairings are refused. */
void mp6_widescreen_pair_rigid_components(int16_t rockModel, const char *rockName,
    int16_t rimModel, const char *rimName, float maxSpan);

/* REPEAT backdrops: scale each mesh's local positions and UVs by k about their
 * centres, so more native-size tiles show instead of larger ones. Updates the
 * objects' cull bounds; re-derived from a native snapshot each tick. */
void mp6_widescreen_extrude_model_repeat(int16_t modelId);

/* ---- Per-object treatment inside one model ---- */

/* Name predicate for the selective helpers: nonzero to treat the object. */
typedef int (*MP6WSNameMatchFn)(const char *name);

/* mp6_widescreen_tile_x whose companions draw only the meshes `show` accepts:
 * a set's repeating rails carry on without its one-off props. */
void mp6_widescreen_tile_x_meshes(int16_t modelId, float period, float nativeHalfView,
                                  MP6WSNameMatchFn show);

/* Grow only the matching direct children of the root horizontally about the
 * model's centre (rotation-aware; vertex buffers, since the model's motion
 * owns the objects' transforms). The title collage's background widens while
 * the characters and logo stay native. */
void mp6_widescreen_extrude_model_selective_horizontal(int16_t modelId, MP6WSNameMatchFn match);

/* Scale one flat backdrop object's XY by k (plus 1% overscan) about its
 * horizontal centre and a vertical anchor (-1 bottom, 0 middle, +1 top). */
void mp6_widescreen_scale_backdrop(int16_t modelId, const char *objName, int anchor);

/* Move matching objects' rest X (mesh.base.pos.x) outward:
 * x = native + bias * (k - 1) * (native - centerX). Writing base, not curr or
 * vertices, keeps each object's own drift animation. Pass one centerX snapshot
 * to every call on a model: an earlier call moves the objects a fresh centre
 * would be measured from. */
void mp6_widescreen_extrude_model_selective_reposition_x(int16_t modelId, MP6WSNameMatchFn match, float bias, float centerX);
/* The same with a lower bound on the result, for objects straddling centerX
 * that the scale alone barely moves. Applied only when k > 1. */
void mp6_widescreen_extrude_model_reposition_x_clamped(int16_t modelId, MP6WSNameMatchFn match, float bias, float centerX, float clampMinX);

/* 9-slice extend of a CLAMP grid mesh: only vertices on the object's own
 * min/max X or Z move outward by k, so interior tiles and decals stay native.
 * Unrotated objects at the local origin. */
void mp6_widescreen_extrude_model_border_xz(int16_t modelId, const char *objName);

/* Split each mesh at its centre and translate the halves apart by
 * halfWidth * (k - 1). */
void mp6_widescreen_split_separate_x(int16_t modelId);
/* The same split for one named object that reaches both 4:3 edges. */
void mp6_widescreen_split_object_x(int16_t modelId, const char *objName);

/* A second, hidden instance of the floor asset gets border_xz, so the original
 * floor stays the only shadow receiver and its projected shadows stay native.
 * The duplicate's outer cells sample shadow-free texture bands (Party's
 * 25-vert "yuka" layout; mdmini's and mdsing's floors repeat their plank
 * strip). Margin shadows are absent rather than distorted. */
void mp6_widescreen_floor_border_fill_dup(int32_t dataNum, const char *objName);
/* Kill every duplicate at scene teardown. */
void mp6_widescreen_floor_border_fill_dup_kill_all(void);

/* ---- Scene-specific extensions ---- */

/* Mode-select checker sky: per side, enough strip quads to continue the
 * checker at native scale (periods in texels per half; kCap sizes the fixed
 * capacity). Take the decorations' centre from
 * mp6_widescreen_model_center_x_widened() before calling. */
void mp6_widescreen_extend_tiles(int16_t modelId, const char *objName,
                                 float halfW, int32_t texW,
                                 int32_t periodPxL, int32_t periodPxR, float kCap);

/* Reflect a curved end cap: duplicate faces [firstFace, lastFace] (QUADs of one
 * rigid strip) across the seam edge seamVertexA-B. Shown at native density for
 * k > 1, collapsed to the seam midpoint at 4:3. */
void mp6_widescreen_extend_reflected_face_range(int16_t modelId, const char *objName,
                                                int32_t firstFace, int32_t lastFace,
                                                int16_t seamVertexA, int16_t seamVertexB);

/* Party swirl disc: a 16-quad rim ring whose outer loop scales by k and
 * samples the rim's own UVs. Register on the base model before its
 * Hu3DModelLink twin is created so both share the buffers. */
void mp6_widescreen_extend_ring(int16_t modelId, const char *objName);
/* Ring variant for patterned discs: outer UVs mirror the radial excursion. */
void mp6_widescreen_extend_ring_reflect_uv(int16_t modelId, const char *objName);
/* Edge-colour continuation for an untextured planar backdrop (axis 1 = XZ,
 * 2 = XY). */
void mp6_widescreen_extend_color_rim(int16_t modelId, const char *objName,
                                    int axis, float centerX, float centerOther);
/* XY colour rim plus a bottom strip at bottomY that also shows at 4:3 (an
 * asset gap at native height). */
void mp6_widescreen_extend_color_rim_bottom(int16_t modelId, const char *objName,
                                           float centerX, float centerY, float bottomY);

/* Party proscenium pillar: the outer edge vertices are duplicated and moved to
 * +-800k, bridged by quads that sample the edge's own UVs, so the border art
 * continues with no split, Z push or stretch. Keeps the model's shadow-map
 * receiver flags across the re-bake. */
void mp6_widescreen_extend_pillar_edge(int16_t modelId, const char *objName);

/* Results theatre: the same pinned-UV strips on the side columns and upper
 * cloud borders. */
void mp6_widescreen_extend_results_set(int16_t modelId);

/* The decoration centre as if objName were widened, from transformed
 * vertices. Snapshot before extend_tiles and pass to both reposition calls. */
float mp6_widescreen_model_center_x_widened(int16_t modelId, const char *objName);

/* ---- Cameras ----
 * The Hu3D camera setters take native 640-wide coordinates and aspect; these
 * map only horizontal projection and rectangles (never FOV, clip planes, pose
 * or vertical framing). Creation and destruction reset each opt-in. */
void mp6_widescreen_camera_created(int bits);
void mp6_widescreen_camera_forget(int bits);
void mp6_widescreen_camera_perspective(int index, float aspect);
void mp6_widescreen_camera_viewport(int index, float x, float width);
void mp6_widescreen_camera_scissor(int index, unsigned int x, unsigned int width);
void mp6_widescreen_camera_reapply(void);
/* Native coordinates while the camera renders a fixed-size texture. */
void mp6_widescreen_camera_native_target(int bits, int enabled);
/* Keep a world-projected mask (bus windows) native width, recentred. */
void mp6_widescreen_camera_centered_scissor(int bits, int enabled);
/* Widen these cameras only up to maxScale, cropping top and bottom beyond. */
void mp6_widescreen_camera_max_scale(int bits, float maxScale);
/* Gameplay views that must see no more than at 4:3 (m603's four photo panes):
 * native aspect and rectangles, the whole native layout centred on the wide
 * frame. The margins stay the cleared background. */
void mp6_widescreen_camera_native_centered(int bits, int enabled);
/* How much wider than native this camera's view is (1.0f when it is kept
 * native), for overlays a scene draws in view space across a pane. */
float mp6_widescreen_camera_view_scale(int index);
float mp6_widescreen_camera_draw_fov(int index, float fov);

/* For actors a cut-scene stages just outside the 4:3 frame (m650's results
 * Chomp): the world offset that keeps them as far outside the wide frame.
 * Returns 0 with a zero offset at 4:3 or inside the frame. Never for gameplay. */
int mp6_widescreen_offstage_offset(int bits, const float point[3], float offset[3]);
/* For actors a cut-scene moves through and beyond the 4:3 frame (m657's
 * results fly-by): the world offset along the camera's right axis that puts
 * the point at the same fraction of the wide frame's width as it has of the
 * native one (its sideways distance from the view axis times the widening).
 * Parked past the native edge it stays past the wide edge, and it crosses the
 * frame on the same ticks. Returns 0 with a zero offset at 4:3. Never for
 * gameplay: offset only the drawn model. */
int mp6_widescreen_native_stretch_offset(int bits, const float point[3], float offset[3]);
/* 1 when a sphere reaches into the widened frame of a camera in `bits`; always
 * 0 at 4:3. For showing props a scene hid outside 4:3 (m602's audience). */
int mp6_widescreen_margin_visible(int bits, const float point[3], float radius);

/* For gameplay actors the native frame hides until they cross its edge (m660's
 * Boos): a registered model draws its materials' opacity (times whatever the
 * game's own transparency is) by the share of a sphere of `radius` world units
 * that lies within the native 4:3 width of the cameras in `bits`: 0 wholly
 * outside, 1 wholly inside, linear while it crosses. The sphere sits on the
 * centre of the model's mesh bounds, placed as drawn (pos, rot, scale), and is
 * evaluated each draw. A particle model (radius unused) fades each particle by
 * its own position and half size instead. View-only (port-owned draw state;
 * nothing the game reads), and exactly 1 at 4:3. bits 0 unregisters;
 * Hu3DModelKill forgets it. */
void mp6_widescreen_native_fade(int16_t modelId, int bits, float radius);
/* A part drawn as its own model (a face, a shadow caster) takes its leader's
 * factor, so the whole actor fades as one. */
void mp6_widescreen_native_fade_follow(int16_t modelId, int16_t leaderId);
/* The draw paths' factor for a model slot: 1.0f unless registered and wide. */
float mp6_widescreen_native_fade_model(int modelIndex);
/* Raster materials, the stock map and RT's separate shadow-only draw
 * must combine edge fading with the game's transparency identically. */
static inline float mp6_widescreen_faded_inv_alpha(float inverseAlpha, float fade)
{
    return fade >= 1.0f ? inverseAlpha : 1.0f - (1.0f - inverseAlpha) * fade;
}
int mp6_widescreen_native_fade_registered(int modelIndex);
/* One particle at a model-space point of a registered particle model. */
float mp6_widescreen_native_fade_particle(int modelIndex, const float point[3], float radius);

/* ---- 2D ---- */

/* Resize a tiled sprite band, keeping its group ID and draw order. */
int16_t mp6_widescreen_sprite_band(int16_t group, int nativeCount, int tileMember,
                                 float tileWidth, float left, float right);

/* A scrolling esprite field wrapped inside its native span (results checker):
 * companions draw one continuous grid of `cell` tiles at espIds[0]'s phase.
 * begin after creating it, update after each tick's positions, forget before
 * killing the sprites. */
void mp6_widescreen_esp_scroll_begin(const int32_t *espIds, float cell,
                                     float periodX, float periodY);
void mp6_widescreen_esp_scroll_update(const int32_t *espIds);
void mp6_widescreen_esp_scroll_forget(const int32_t *espIds);
/* Called by the sprite manager before group IDs can be reused. -1 resets all. */
void mp6_widescreen_esp_scroll_invalidate(int16_t group);

/* Shared by regular sprites and the minigame score-box draw hook. */
struct HuSprite_s;
void mp6SprScissorSet(struct HuSprite_s *sp);

/* Full-screen menu cameras: the same setters in one call. */
void mp6_widescreen_camera_widen(int cameraBit, float fov, float nearZ, float farZ, float aspectBase, float vpH);

#define mp6_widescreen_debug_dump_model(id, label) ((void)0)
#define mp6_widescreen_debug_dump_verts(id, name, label) ((void)0)
#define mp6_widescreen_debug_dump_world_bbox(id, label) ((void)0)

/* Once per tick from VIWaitForRetrace: re-derive every registered model, buffer
 * and camera. Turning widescreen off restores geometry once. */
void mp6_widescreen_reapply(void);

/* Animated water: reflected faces whose row edges follow the evaluated shape. */
void mp6_widescreen_extend_shape_mirror(int16_t modelId, const char *objName);
void mp6_widescreen_shape_update(int16_t modelId);

/* HUSPR attribute (an unused native bit) for flat full-screen tint sprites:
 * drawing widens them about the HUD centre. Not for pictures or panels. */
#define MP6_HUSPR_ATTR_WIDE_BACKDROP 0x1000

#ifdef __cplusplus
}
#endif

#endif /* MP6_WIDESCREEN_H */
