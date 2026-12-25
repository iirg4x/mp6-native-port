#include "mp6_rt_shadow_requirement.hpp"

#include <cassert>

int main() {
    using mp6::rt::shadow_replacement_complete;
    mp6::rt::ShadowRequirements frame;
    assert(frame.pending_camera() == -1);
    assert(shadow_replacement_complete(frame.take(0), false, false));

    assert(frame.require(0, MP6_RT_STOCK_SHADOW_DECAL));
    assert(frame.require(1, MP6_RT_STOCK_SHADOW_PROJECTOR));
    assert(frame.require(2, MP6_RT_STOCK_SHADOW_DECAL));
    assert(frame.require(2, MP6_RT_STOCK_SHADOW_PROJECTOR));
    assert(frame.pending_camera() == 0);

    const auto decal = frame.take(0);
    assert(shadow_replacement_complete(decal, true, false));
    assert(!shadow_replacement_complete(decal, false, false));
    assert(frame.take(0) == 0);
    assert(frame.pending_camera() == 1);

    const auto projector = frame.take(1);
    assert(!shadow_replacement_complete(projector, true, false));
    assert(shadow_replacement_complete(projector, true, true));

    const auto both = frame.take(2);
    assert(both == (MP6_RT_STOCK_SHADOW_DECAL | MP6_RT_STOCK_SHADOW_PROJECTOR));
    assert(!shadow_replacement_complete(both, true, false));
    assert(shadow_replacement_complete(both, true, true));
    assert(frame.pending_camera() == -1);
    assert(!frame.require(-1, MP6_RT_STOCK_SHADOW_DECAL));
    assert(!frame.require(16, MP6_RT_STOCK_SHADOW_PROJECTOR));
    assert(frame.reject());
    assert(!frame.reject());
    frame = {};
    assert(frame.pending_camera() == -1);
    assert(frame.reject());

    // A receiver drawn after its camera's lighting ran (m603: a model sorted
    // after the photo-frame overlay) keeps the stock shadow; a new depth
    // epoch of the camera (it moved, or its depth was cleared) is lit again.
    frame = {};
    assert(!frame.lit(3));
    assert(frame.require(3, MP6_RT_STOCK_SHADOW_PROJECTOR));
    assert(frame.take(3) == MP6_RT_STOCK_SHADOW_PROJECTOR);
    assert(frame.lit(3));
    assert(!frame.lit(2));
    frame.epoch_begin(3);
    assert(!frame.lit(3));
    assert(!frame.lit(-1));
    assert(!frame.lit(16));
    frame.take(5);
    frame = {};
    assert(!frame.lit(5));
}
