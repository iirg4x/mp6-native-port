/* Tiled 2D bands keep their authored centre and tile density in a wide view. */
#include "game/disp.h"
#include "game/esprite.h"
#include "game/sprite.h"
#include "mp6_widescreen.h"
#include <math.h>
#include <string.h>

int16_t mp6_widescreen_sprite_band(int16_t group, int nativeCount, int tileMember,
                                 float tileWidth, float left, float right)
{
    HUSPR_GROUP *old, *next;
    HUSPRITE tile;
    HUSPR_GROUPID replacement;
    HUSPRID *retiredMembers;
    int pairs, count, i;
    float margin = mp6_widescreen_half_width_delta();
    if (group < 0 || group >= HUSPR_GROUP_MAX || nativeCount < 1 || nativeCount >= HUSPR_MAX ||
        tileMember < 0 || tileMember >= nativeCount || !isfinite(tileWidth) ||
        tileWidth <= 0 || !isfinite(margin) || !isfinite(left) || !isfinite(right)) return group;
    old = &HuSprGrpData[group];
    if (old->sprNum < nativeCount || old->sprId == NULL) return group;
    if (margin < 0) margin = 0;
    /* Respect the real sprite pool. An impossible request leaves the live
     * group intact, just like allocation failure below. */
    if (margin / tileWidth > (HUSPR_MAX - nativeCount) / 2) return group;
    pairs = (int)ceilf(margin / tileWidth);
    count = nativeCount + pairs * 2;
    if (old->sprNum == count) return group;
    i = old->sprId[tileMember];
    if (i <= 0 || i >= HUSPR_MAX) return group;
    tile = HuSprData[i];
    if (!tile.data || tile.bg || tile.data3D || tile.hook3D ||
        (tile.attr & (HUSPR_ATTR_FUNC | HUSPR_ATTR_3D))) return group;
    replacement = HuSprGrpCreate((s16)count);
    if (replacement == HUSPR_GROUP_NONE) return group;
    next = &HuSprGrpData[replacement];
    /* Allocate all new sprites before transferring originals. Rollback can
     * then destroy the replacement without touching the player's HUD. */
    for (i = 0; i < pairs * 2; ++i) {
        HUSPRID sprite = HuSprCreate(tile.data, tile.prio, tile.bank);
        if (sprite == HUSPR_NONE) {
            HuSprGrpKill(replacement);
            return group;
        }
        HuSprData[sprite] = tile;
        HuSprData[sprite].groupMtx = NULL;
        HuSprData[sprite].pos.x = (i & 1) ? right + tileWidth * (i / 2 + 1)
                                               : left - tileWidth * (i / 2 + 1);
        HuSprGrpMemberSet(replacement, (s16)(nativeCount + i), sprite);
    }
    for (i = 0; i < nativeCount; ++i) {
        next->sprId[i] = old->sprId[i];
        old->sprId[i] = HUSPR_NONE;
    }
    /* Equal-priority sprites draw in group order. Replacing the group itself
     * moves the entire native band in front of later portrait groups (M656),
     * even though every sprite priority is unchanged. Commit only the grown
     * member list: retain the original group ID, transform and matrix address.
     * The temporary group takes ownership of the retired extra tiles/list. */
    retiredMembers = old->sprId;
    old->sprId = next->sprId;
    next->sprId = retiredMembers;
    next->sprNum = old->sprNum;
    old->sprNum = (s16)count;
    HuSprGrpKill(replacement);
    return group;
}

#define SCROLL_FIELDS 2
/* One continuous grid of companions over the whole wide view: 21:9 needs
 * 16 x 8 for resultDll's 80-unit cells, out of a 400-sprite pool. */
#define SCROLL_POOL 160

typedef struct {
    const int32_t *ids;
    float cell;
    float period[2];
    float last[2];  /* reference tile's previous native position */
    float phase[2]; /* its unwrapped position, reduced per grid span */
    HUSPR_GROUPID sourceGroup;
    HUSPR_GROUPID group;
} ScrollField;

static ScrollField scrollFields[SCROLL_FIELDS];

static ScrollField *scroll_find(const int32_t *espIds)
{
    for (int i = 0; i < SCROLL_FIELDS; ++i)
        if (espIds && scrollFields[i].ids == espIds) return &scrollFields[i];
    return NULL;
}

/* esprite slots are members of one group with member index == slot.
 * ids[0] is the reference tile: every native tile moves with it. */
static HUSPRID scroll_native(const ScrollField *field)
{
    if (!HuSprData || (unsigned)field->sourceGroup >= HUSPR_GROUP_MAX ||
        field->sourceGroup != espGrpIDGet()) return HUSPR_NONE;
    HUSPR_GROUP *esp = &HuSprGrpData[field->sourceGroup];
    int32_t slot = field->ids[0];
    if (slot < 0 || slot >= esp->sprNum || !esp->sprId) return HUSPR_NONE;
    return esp->sprId[slot];
}

static HUSPR_GROUP *scroll_pool(const ScrollField *field)
{
    if ((unsigned)field->group >= HUSPR_GROUP_MAX) return NULL;
    HUSPR_GROUP *pool = &HuSprGrpData[field->group];
    return pool->sprNum == SCROLL_POOL && pool->sprId ? pool : NULL;
}

void mp6_widescreen_esp_scroll_invalidate(int16_t group)
{
    /* A save or overlay change can tear down either group first. A new
     * allocation may have the exact same ID and size as the retired one. */
    for (int i = 0; i < SCROLL_FIELDS; ++i) {
        ScrollField *field = &scrollFields[i];
        if (!field->ids) continue;
        if (group == HUSPR_GROUP_NONE || field->group == group)
            memset(field, 0, sizeof(*field));
        else if (field->sourceGroup == group)
            mp6_widescreen_esp_scroll_forget(field->ids);
    }
}

/* Reach of the sprite's current pattern from its position on one axis. */
static float scroll_reach(const HUSPRITE *sprite, int axis)
{
    const ANIMDATA *anim = sprite->data;
    if (!anim || !anim->pat || anim->patNum < 1) return 0;
    const ANIMPAT *pat = &anim->pat[0];
    float center = axis ? pat->centerY : pat->centerX;
    float size = axis ? pat->sizeY : pat->sizeX;
    return fmaxf(center, size - center) * fabsf(axis ? sprite->scale.y : sprite->scale.x);
}

/* The native field wraps after `period` (697 x 601 for 80-unit cells), which
 * is not a whole number of cells: each wrap leaves a phase seam that travels
 * across the screen, and copies of that span carry it into the margins.
 * Instead the companions form their own grid at the reference tile's
 * unwrapped phase and are drawn over the native field. Each companion keeps
 * one grid identity and jumps a whole grid span only while it is fully
 * outside the wide view, and the companion count never changes while the
 * view does not, so unlocked-FPS blending always pairs a companion with
 * itself. (Swapping identities or toggling visibility used to blend
 * companions between different tiles, opening 1-pixel black gaps.) */
static void scroll_axis(ScrollField *field, int axis, float now, float lo, float hi,
                        float reach, int *count, float *start, float *span)
{
    float delta = now - field->last[axis];
    if (delta < -0.5f * field->period[axis]) delta += field->period[axis];
    else if (delta > 0.5f * field->period[axis]) delta -= field->period[axis];
    field->last[axis] = now;
    /* A whole-cell window that starts and ends past the view by reach + 1. */
    *start = floorf((lo - reach - 1) / field->cell) * field->cell;
    *count = (int)ceilf((hi + reach + 1 - *start) / field->cell);
    *span = *count * field->cell;
    field->phase[axis] = fmodf(field->phase[axis] + delta, *span);
    if (field->phase[axis] < 0) field->phase[axis] += *span;
}

/* Grid position k: integral inputs stay exact, so neighbours share edges. */
static float scroll_slot(float phase, float start, float span, float cell, int k)
{
    float p = phase + cell * k;
    return p - span * floorf((p - start) / span);
}

void mp6_widescreen_esp_scroll_begin(const int32_t *espIds, float cell,
                                     float periodX, float periodY)
{
    if (!espIds || !isfinite(cell) || cell <= 0 || !isfinite(periodX) ||
        periodX < cell || !isfinite(periodY) || periodY < cell) return;
    mp6_widescreen_esp_scroll_forget(espIds);
    ScrollField *field = NULL;
    for (int i = 0; !field && i < SCROLL_FIELDS; ++i)
        if (!scrollFields[i].ids) field = &scrollFields[i];
    if (!field) return;
    *field = (ScrollField){espIds, cell, {periodX, periodY}, {0, 0}, {0, 0},
                           espGrpIDGet(), HUSPR_GROUP_NONE};
    HUSPRID source = scroll_native(field);
    if (source <= 0 || source >= HUSPR_MAX || !HuSprData[source].data) {
        field->ids = NULL;
        return;
    }
    field->last[0] = field->phase[0] = HuSprData[source].pos.x;
    field->last[1] = field->phase[1] = HuSprData[source].pos.y;
    mp6_widescreen_esp_scroll_update(espIds);
}

void mp6_widescreen_esp_scroll_update(const int32_t *espIds)
{
    ScrollField *field = scroll_find(espIds);
    float margin = mp6_widescreen_half_width_delta();
    int used = 0;
    if (!field) return;
    if (!isfinite(margin) || margin < 0) margin = 0;
    HUSPRID source = scroll_native(field);
    const HUSPRITE *native = source > 0 && source < HUSPR_MAX ? &HuSprData[source] : NULL;
    if (native && (!native->data || native->bg || native->data3D || native->hook3D ||
                   (native->attr & (HUSPR_ATTR_FUNC | HUSPR_ATTR_3D)))) native = NULL;
    int columns = 0, rows = 0;
    float startX = 0, startY = 0, spanX = 0, spanY = 0;
    if (native) {
        /* Track the phase even without margins, so a live widen is in step. */
        scroll_axis(field, 0, native->pos.x, -margin, HU_DISP_WIDTH + margin,
                    scroll_reach(native, 0), &columns, &startX, &spanX);
        scroll_axis(field, 1, native->pos.y, 0, HU_DISP_HEIGHT,
                    scroll_reach(native, 1), &rows, &startY, &spanY);
    }
    if ((!native || margin <= 0) && field->group == HUSPR_GROUP_NONE) return;
    if (field->group == HUSPR_GROUP_NONE) {
        field->group = HuSprGrpCreate(SCROLL_POOL);
        if (field->group == HUSPR_GROUP_NONE) {
            field->ids = NULL;
            return;
        }
    }
    HUSPR_GROUP *group = scroll_pool(field);
    if (!group || !HuSprData) {
        field->ids = NULL;
        return;
    }
    if (native && margin > 0 && columns > 0 && rows > 0 &&
        columns <= SCROLL_POOL / rows) {
        for (int row = 0; row < rows; ++row) {
            float y = scroll_slot(field->phase[1], startY, spanY, field->cell, row);
            for (int column = 0; column < columns; ++column, ++used) {
                HUSPRID sprite = group->sprId[used];
                if (sprite == HUSPR_NONE) {
                    /* Each companion holds its own reference to the shared
                     * animation, so teardown order against the field is free. */
                    sprite = HuSprCreate(native->data, native->prio, native->bank);
                    if (sprite == HUSPR_NONE) {
                        /* Keep the native grid intact if the pool runs out. */
                        mp6_widescreen_esp_scroll_forget(espIds);
                        return;
                    }
                    HuSprGrpMemberSet(field->group, (s16)used, sprite);
                }
                if (sprite <= 0 || sprite >= HUSPR_MAX || !HuSprData[sprite].data) continue;
                ANIMDATA *data = HuSprData[sprite].data;
                HuSprData[sprite] = *native;
                HuSprData[sprite].data = data;
                HuSprData[sprite].groupMtx = NULL;
                /* Just above the native tiles, below anything drawn on them. */
                HuSprData[sprite].prio = native->prio - 1;
                HuSprData[sprite].pos.x =
                    scroll_slot(field->phase[0], startX, spanX, field->cell, column);
                HuSprData[sprite].pos.y = y;
            }
        }
    }
    for (int k = used; k < SCROLL_POOL; ++k) {
        HUSPRID sprite = group->sprId[k];
        if (sprite > 0 && sprite < HUSPR_MAX && HuSprData[sprite].data)
            HuSprData[sprite].attr |= HUSPR_ATTR_DISPOFF;
    }
}

void mp6_widescreen_esp_scroll_forget(const int32_t *espIds)
{
    ScrollField *field = scroll_find(espIds);
    if (!field) return;
    HUSPR_GROUPID group = scroll_pool(field) ? field->group : HUSPR_GROUP_NONE;
    memset(field, 0, sizeof(*field));
    if (group != HUSPR_GROUP_NONE) HuSprGrpKill(group);
}
