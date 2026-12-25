/* m699 collision callback behavior and native layout regression.
 * The Python test inserts the actual patched callbacks and private sound
 * views. Complete canonical headers and registered character aliases are
 * used exactly as in the game; only external side effects are spied.
 */
#include <assert.h>
#include <stddef.h>
#include <string.h>
#include "REL/m699Dll/collision.h"
#include "REL/m699Dll/m699_work_record_prefix_v3.h"
#include "REL/m699Dll/m699_natural_views.h"

/* M699_SOUND_TYPES */

_Static_assert(offsetof(M699EventSource, object) ==
    offsetof(M699CollisionRecord, identity), "sound callback registered owner");
_Static_assert(offsetof(M699SoundEvent, type) ==
    offsetof(M699CollisionRecord, state), "sound callback registered state");
_Static_assert(offsetof(M699SoundWork, effectPosition) ==
    M699_WORK_OFFSET(0x7C), "sound position shares canonical model owner");
_Static_assert(offsetof(M699SoundWork, distanceVector) ==
    M699_WORK_OFFSET(0x88), "sound vector shares canonical model owner");
_Static_assert(offsetof(M699SoundWork, soundState) ==
    M699_WORK_OFFSET(0x388), "sound state shares canonical model owner");
_Static_assert(sizeof(M699SoundWork) <= sizeof(M699Record),
    "sound view fits canonical model owner");

typedef M699CharacterWorkPrefix M699CharacterState;
_Static_assert(offsetof(M699CharacterWorkPrefix, object) ==
    offsetof(M699CollisionRecord, identity), "registered character owner");
_Static_assert(offsetof(M699CharacterWorkPrefix, initialPositionAddress) ==
    offsetof(M699CollisionRecord, shape) + offsetof(M699CollisionActor, position),
    "registered character position");
_Static_assert(offsetof(M699CharacterWorkPrefix, boundary) ==
    offsetof(M699CollisionRecord, shape) + offsetof(M699CollisionActor, extent),
    "registered character extent");

static int g_pad_calls;
static int g_effect_calls;
static int g_camera_calls;
static int g_sound_calls;
static s32 g_last_sound;
static M699CharacterState *g_camera_owner;

static void m699_test_pad(s32 player, s32 duration, s32 off, s32 on) {
    (void)player; (void)duration; (void)off; (void)on; ++g_pad_calls;
}
static void m699_test_effect(OMOBJ *object, s32 effect) {
    (void)object; (void)effect; ++g_effect_calls;
}
static void *m699_test_camera_query(void *position, void *rotation) {
    (void)position; (void)rotation; return g_camera_owner;
}
static void m699_test_camera_set(void *position, f32 blend, void *rotation, void *target) {
    (void)position; (void)blend; (void)rotation; (void)target; ++g_camera_calls;
}
static f32 m699_test_magnitude(const Vec *value) {
    /* Tests use nonnegative vectors on the x axis. */
    return value->x;
}
static s32 m699_test_sound(s32 sound, Vec *position) {
    assert(position->x == 37.0f);
    ++g_sound_calls;
    g_last_sound = sound;
    return 0;
}

/* The runner inserts the actual patched function at this declaration. */
static s32 m699_callback_under_test(M699CollisionRecord *motion,
                                    M699CollisionRecord *event);
/* M699_SOUND_FUNCTION */

static void reset_spies(void) {
    g_pad_calls = g_effect_calls = g_camera_calls = 0;
    g_sound_calls = 0;
    g_last_sound = 0;
    g_camera_owner = NULL;
}

static void test_state0_lower(void) {
    M699CharacterState motion_state = { .readPadInput = 1 };
    M699CharacterState event_state = { 0 };
    OMOBJ motion_obj = { .data = &motion_state }, event_obj = { .data = &event_state };
    Vec motion_pos = { 0, 0, 0 }, event_pos = { 0, -100, 0 };
    M699CollisionRecord *motion = (void *)&motion_state;
    M699CollisionRecord *event = (void *)&event_state;
    reset_spies();
    motion_state.object = &motion_obj;
    motion_state.initialPositionAddress = &motion_pos;
    motion_state.boundary = 10.0f;
    event_state.object = &event_obj;
    event_state.initialPositionAddress = &event_pos;
    event_state.boundary = 20.0f;
    event->status = (s32)0x13579bdf;
    motion->status = (s32)0x2468ace0;
    assert(m699_callback_under_test(motion, event) == 1);
    assert(motion_state.lowerMotionTriggered == 1);
    assert(motion_state.upperMotionTriggered == 0);
    assert(g_pad_calls == 1 && g_effect_calls == 0 && g_camera_calls == 0);
    assert(motion_state.collisionSource == &event_state);
}

static void test_state0_upper(void) {
    M699CharacterState motion_state = { .readPadInput = 1 };
    M699CharacterState event_state = { 0 };
    OMOBJ motion_obj = { .data = &motion_state }, event_obj = { .data = &event_state };
    Vec motion_pos = { 0, 0, 0 }, event_pos = { 0, 100, 0 };
    M699CollisionRecord *motion = (void *)&motion_state;
    M699CollisionRecord *event = (void *)&event_state;
    reset_spies(); g_camera_owner = &motion_state;
    motion_state.object = &motion_obj;
    motion_state.initialPositionAddress = &motion_pos;
    motion_state.boundary = 10.0f;
    event_state.object = &event_obj;
    event_state.initialPositionAddress = &event_pos;
    event_state.boundary = 20.0f;
    assert(m699_callback_under_test(motion, event) == 1);
    assert(motion_state.upperMotionTriggered == 1);
    assert(g_pad_calls == 1 && g_effect_calls == 1 && g_camera_calls == 1);
    assert(motion_state.cooldown == 0x1e);
    assert(motion_state.collisionSource == &event_state);
}

static void test_state12_box(void) {
    M699CharacterState motion_state = { 0 };
    OMOBJ motion_obj = { .data = &motion_state };
    Vec motion_pos = { 3, 4, 5 }, motion_velocity = { 0, 0, 0 };
    M699CollisionRecord *motion = (void *)&motion_state;
    M699CollisionRecord event = { 0 };
    motion_state.object = &motion_obj;
    motion_state.initialPositionAddress = &motion_pos;
    motion_state.positionAddress = &motion_velocity;
    motion_state.verticalOffset = 2.0f;
    motion_state.motionData.movementSpeed = 10.0f;
    motion_state.motionData.verticalSpeed = 8.0f;
    event.state = 12;
    event.shape.box.maximum.y = 5.0f;
    event.status = (s32)0x2468ace0; /* stale duration/status sentinel */
    {
        f32 wrong_actor_height = 1000.0f;
        size_t wrong_offset = offsetof(M699CollisionRecord, shape) +
            offsetof(M699CollisionActor, savedPosition) + offsetof(Vec, y);
        size_t correct_offset = offsetof(M699CollisionRecord, shape) +
            offsetof(Vec, y) + sizeof(Vec);
        assert(wrong_offset != correct_offset);
        memcpy((unsigned char *)&event + wrong_offset,
            &wrong_actor_height, sizeof wrong_actor_height);
    }
    assert(m699_callback_under_test(motion, &event) == 1);
    assert(motion_velocity.x == -7.0f);
    assert(motion_velocity.y == 4.0f);
    assert(motion_state.countdown == 0x18);
    motion_pos.x = -3.0f;
    motion_velocity.x = 0.0f;
    assert(m699_callback_under_test(motion, &event) == 1);
    assert(motion_velocity.x == 7.0f);
}

static void test_sound_callback_returns(void) {
    M699Record owner = { 0 };
    M699SoundWork *work = (void *)&owner;
    OMOBJ object = { .data = &owner };
    M699CollisionRecord actor = { 0 }, event = { 0 };
    actor.identity = &object;
    work->effectPosition.x = 37.0f;
    work->distanceVector.x = 2.0f;
    reset_spies();
    assert(m699_sound_under_test((void *)&actor, (void *)&event) == 0);
    assert(g_sound_calls == 0 && work->soundState == 0);
    event.state = 12;
    assert(m699_sound_under_test((void *)&actor, (void *)&event) == 0);
    assert(g_sound_calls == 1 && g_last_sound == 0x924 && work->soundState == 6);
    event.state = 14;
    assert(m699_sound_under_test((void *)&actor, (void *)&event) == 0);
    assert(g_sound_calls == 1); /* Existing cooldown suppresses replay. */
    work->soundState = 0;
    assert(m699_sound_under_test((void *)&actor, (void *)&event) == 0);
    assert(g_sound_calls == 2 && g_last_sound == 0x925);
    event.state = 10;
    work->soundState = 0;
    assert(m699_sound_under_test((void *)&actor, (void *)&event) == 0);
    assert(g_sound_calls == 3 && g_last_sound == 0x922);
    work->soundState = 0;
    work->distanceVector.x = 0.0f;
    assert(m699_sound_under_test((void *)&actor, (void *)&event) == 0);
    assert(g_sound_calls == 3 && work->soundState == 0);
}

int main(void) {
    test_state0_lower();
    test_state0_upper();
    test_state12_box();
    test_sound_callback_returns();
    return 0;
}
