/* Exercise the real per-frame callbacks and object deletion together. */
#include "game/object.h"
#include "game/board/object_data.h"
#include <assert.h>
#include <stdlib.h>

static struct { int metalF, biriQF, dispF; } player;
static OMOBJMAN manager;
static HU3D_MODELID models[2] = {-1, -1};
static int exiting, payload, payloadFrees, modelFrees, effectsKilled;
static OMOBJ *confettiOMObj;
static void *particles;
static int hooksKilled;

static void *allocate_particles(size_t bytes)
{
    assert(!particles);
    particles = malloc(bytes);
    assert(particles);
    return particles;
}

static void release(void *p)
{
    if (p == particles && particles) {
        free(particles);
        particles = NULL;
        ++payloadFrees;
    } else if (p == &payload) {
        ++payloadFrees;
    } else {
        assert(p == models);
        ++modelFrees;
    }
}

#define HuMemDirectFree release
#define mp6OmCensusOn() 0
#define mp6OmcSym(...) ((void)0)
#define printf(...) ((void)0)
#define omDelMember(...) assert(0)
#define fn_8000DD9C() (&manager)
#define mbExitCheck() exiting
#define lbl_80265750 (&player)
#define mbObjGet(...) (&player)
#define mbObjMetalTPLvlSet(...) ((void)0)
#define mbObjBiriQColorSet(...) ((void)0)
#define fn_800269E8(...) ((void)0)
#define fn_80026A44(...) ((void)0)
#define BiriQEffectCreate(...) assert(0)
#define PlayerMetalKill(...) (++effectsKilled)
#define PlayerBiriQKill(...) (++effectsKilled)
#define fn_8003AB38(man, prio, mdl, mtn, grp, fn) ((OMOBJWORK *)manager.property)->objData
#define HuMemDirectMallocNum(heap, bytes, id) allocate_particles(bytes)
#define HuPrcSleep(...) assert(0)
#define fn_800260F4(...) 13
#define fn_80026B64(...) ((void)0)
#define fn_800262D0(id) do { assert((id) == 13); ++hooksKilled; } while (0)
#define mbObjCreate(...) 17
#define mbObjLayerSet(...) ((void)0)
#define mbObjDispSet(...) ((void)0)
#define mbObjKill(id) do { assert((id) == 17); ++effectsKilled; } while (0)
#define mbRandMod(n) 0
#define frandf() 0.5f
#define mbSinDeg(a) 0.0f
#define mbCosDeg(a) -1.0f
#include "callbacks.inc"

static void check(OMOBJ_FUNC update, int frames, int onExit, int withData)
{
    OMOBJ object = {.next = -1, .prev = -1, .grpNo = -1, .mdlId = models};
    OMOBJWORK work = {.objData = &object, .objIdx = 1};
    manager.property = &work;
    object.data = withData ? &payload : NULL;
    exiting = onExit;
    payloadFrees = modelFrees = effectsKilled = 0;
    for (int i = 1; i < frames; ++i) {
        update(&object);
        assert(work.objIdx == 1 && !payloadFrees && !modelFrees && !effectsKilled);
    }
    update(&object);
    assert(work.objIdx == 0 && !object.data && !object.mdlId);
    assert(effectsKilled == 1 && payloadFrees == withData && modelFrees == 1);
}

static void check_confetti(int reset, int onExit)
{
    OMOBJ object = {.next = -1, .prev = -1, .grpNo = -1};
    OMOBJWORK work = {.objData = &object, .objIdx = 1};
    HuVecF origin = {1, 2, 3};
    manager.property = &work;
    exiting = payloadFrees = effectsKilled = hooksKilled = 0;
    mbEffConfettiCreate(&origin, 2, 10.0f);
    assert(confettiOMObj == &object && object.data == particles && particles);
    CONFETTIEFFDATA *pieces = object.data;
    assert(pieces[0].time == -1 && pieces[1].time == -1);
    EffConfettiOMExec(&object);
    assert(pieces[0].time == 119 && pieces[1].time == -1);
    if (reset) {
        mbEffConfettiReset();
        assert(pieces[0].time == 16 && pieces[1].time == -1);
        for (int i = 0; i < 17; ++i) {
            EffConfettiOMExec(&object);
            assert(!payloadFrees && !effectsKilled && !hooksKilled);
            assert(pieces[1].time == -1);
        }
    } else if (onExit) {
        exiting = 1;
    } else {
        mbEffConfettiKill();
    }
    EffConfettiOMExec(&object);
    assert(!work.objIdx && !confettiOMObj && !object.data && !particles);
    assert(payloadFrees == 1 && effectsKilled == 1 && hooksKilled == 1);
}

int main(void)
{
    for (int withData = 0; withData <= 1; ++withData) {
        check(PlayerMetalOMExec, 20, 0, withData);
        check(PlayerBiriQOMExec, 1, 0, withData);
        check(PlayerMetalOMExec, 1, 1, withData);
        check(PlayerBiriQOMExec, 1, 1, withData);
    }
    check_confetti(0, 0);
    check_confetti(0, 1);
    check_confetti(1, 0);
    return 0;
}
