#ifndef MP6_AO_FOREGROUND_POLICY_H
#define MP6_AO_FOREGROUND_POLICY_H

#include "game/hu3d.h"
#include "mp6_grounding.h"
#include <string.h>

/* Port-owned HSF_OBJECT flag, independent of rebuilt display-list data. */
#define MP6_HSF_BACKGROUND (1u << 29)
/* Fixed vertex colors can be replayed for an additive light volume. */
#define MP6_HSF_STATIC_ADDITIVE (1u << 26)
/* Some props also use a motion timing hook to signal gameplay events. */
#define MP6_HSF_TIMED_PROP (1u << 25)
/* Scripted crowds can use ordinary model animation without a timing hook. */
#define MP6_HSF_SPECTATOR (1u << 21)

/* Use the same actor identity for foreground coverage and direct lighting. */
static inline int mp6_hsf_actor(const HU3D_DRAW_OBJ *draw)
{
    return !(draw->object->flags & MP6_HSF_TIMED_PROP) &&
           (draw->model->timingHook != NULL || (draw->object->flags & MP6_HSF_SPECTATOR));
}

/* Towering Treetop's day/night water asset. Its three animated meshes write
 * depth, unlike ordinary transparent foliage. Identify the authored model,
 * not generic names such as "test" or every depth-writing cutout. */
static inline int mp6_ao_water_surface(const HU3D_DRAW_OBJ *draw)
{
    const HSF_DATA *hsf=draw->model->hsf;
    return hsf && hsf->root && hsf->root->name &&
           !strcmp(hsf->root->name,"mizu3") &&
           !(draw->model->attr & (HU3D_ATTR_HOOKFUNC|HU3D_ATTR_COLOR_NOUPDATE));
}

/* Stage sky can be a dome or panels close behind the gameplay in camera
 * depth. Use its authored name (e.g. "sky" or "sora") or an asset role. */
static inline int mp6_ao_sky_mesh(const HU3D_DRAW_OBJ *draw)
{
    const HSF_OBJECT *object = draw->object;
    if (!object || (draw->model->attr & (HU3D_ATTR_HOOKFUNC | HU3D_ATTR_COLOR_NOUPDATE))) return 0;
    const char *name = object->name;
    return (object->flags & MP6_HSF_BACKGROUND) ||
           (name && (!strncmp(name, "sky", 3) || !strncmp(name, "sora", 4)));
}

/* Keep raster coverage and ray occluder classification in sync. */
static inline int mp6_ao_background_surface(const HU3D_DRAW_OBJ *draw)
{
    return mp6_ao_sky_mesh(draw) || mp6_ground_is_background(draw->model, draw->object);
}

enum {
    MP6_AO_COVERAGE_NONE,
    MP6_AO_COVERAGE_ALPHA,
    MP6_AO_COVERAGE_ADDITIVE,
};

/* Match FaceDraw's depth-tested, non-writing blend modes.
 * Such a surface contributes color, but the scene depth belongs to something
 * behind it. Applying that receiver's AO to this color produces foreground
 * leaks. This is a draw-state property, not a board/model/texture allowlist.
 * Despite their names, ZWRITE_OFF / DISABLE_ZWRITE force the depth-writing
 * cutout branch in FaceDraw; keep that existing behavior unchanged. */
static inline int mp6_ao_foreground_blend(const HU3D_DRAW_OBJ *draw, const HSF_FACE *face)
{
    const HSF_OBJECT *o=draw->object;
    const HSF_MATERIAL *m=o->mesh.material+(face->mat&0xFFF);
    const HSF_CONSTDATA *c=o->constData;
    const unsigned flags=o->flags|m->flags;
    if (flags&(HSF_MATERIAL_MATHOOK|HSF_MATERIAL_REFLECTMODEL|HSF_MATERIAL_SRCCOL|
               HSF_MATERIAL_INVCOL|HSF_MATERIAL_DISABLE_ZWRITE|HSF_MATERIAL_NEAR) ||
        draw->model->attr&(HU3D_ATTR_HOOKFUNC|HU3D_ATTR_REFLECT_MODEL|HU3D_ATTR_ZCMP_OFF|
                          HU3D_ATTR_ZWRITE_OFF|HU3D_ATTR_COLOR_NOUPDATE)) return MP6_AO_COVERAGE_NONE;
    if ((o->flags & MP6_HSF_STATIC_ADDITIVE) && (flags & HSF_MATERIAL_ADDCOL) && m->vtxMode==5)
        return MP6_AO_COVERAGE_ADDITIVE;
    if (m->invAlpha==0 && !(m->pass&0xF) && !(c->attr&HU3D_CONST_ALTBLEND)) return MP6_AO_COVERAGE_NONE;
    if (!(flags & HSF_MATERIAL_ADDCOL)) return MP6_AO_COVERAGE_ALPHA;
    /* Animated surfaces such as Blooper Scooper's whirlpool use vertex
     * alpha for the moving water line. Retain their original GX submission
     * instead of re-reading the color array during the foreground pass. */
    if (m->vtxMode==5 && (c->attr&HU3D_CONST_VERTEX_ALPHA)) return MP6_AO_COVERAGE_NONE;
    return MP6_AO_COVERAGE_ADDITIVE;
}

/* An additive glow contributes light without supplying a foreground depth
 * or reducing the transmission of the surface behind it. */
static inline int mp6_ao_foreground_eligible(const HU3D_DRAW_OBJ *draw, const HSF_FACE *face)
{
    return mp6_ao_foreground_blend(draw,face)==MP6_AO_COVERAGE_ALPHA;
}

/* The spectator's unlit facial features use a separate texture over the
 * lit head. Their soft edges need the original color and opacity. A mesh
 * silhouette would cover even the transparent parts of the texture. */
static inline int mp6_ao_spectator_detail(const HU3D_DRAW_OBJ *draw, const HSF_FACE *face)
{
    if (!(draw->object->flags & MP6_HSF_SPECTATOR)) return 0;
    const HSF_MATERIAL *m=draw->object->mesh.material+(face->mat&0xFFF);
    return m->vtxMode==0 && m->attrNum==1 && (m->pass&0xF) && m->invAlpha==0.0f &&
           mp6_ao_foreground_eligible(draw,face);
}

#endif
