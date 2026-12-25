#ifndef MP6_BAY_SURFACE_H
#define MP6_BAY_SURFACE_H

/* Castaway Bay's wake cards are at -184.5. The small raft bottoms are
 * around -195 and the iron hull rises to -188 as it rolls. Use one
 * waterline for the rendered shelf and its shoreline distance field. */
#define MP6_BAY_LEVEL (-185.75f)

typedef struct {
    int docks[2];
    float flow[4]; /* XZ texture offset in world units, then delta per game tick. */
} MP6BayFrame;

static inline void mp6_bay_flow(MP6BayFrame *frame, float s, float t, float width, float depth)
{
    /* The board generates UVs as (position - min) / (0.05 * extent).
     * Follow those very offsets, including turns, variable speed and pauses. */
    const float x = s * (.05f * width);
    const float z = t * (.05f * depth);
    frame->flow[2] = x - frame->flow[0];
    frame->flow[3] = z - frame->flow[1];
    frame->flow[0] = x;
    frame->flow[1] = z;
}

static inline float mp6_bay_height(float rest, float animated, float z)
{
    /* The native displacement is one-sided, as much as 120 units BELOW
     * rest. Keep the authored phases, but limit the sheltered basin to
     * one unit of heave. Blend back to the distant sea behind the island.
     * The horizon row has no vertical animation and must stay at rest. */
    const float delta = animated - rest;
    const float sheltered = MP6_BAY_LEVEL + (delta + 60.f) * (1.f / 120.f);
    if (z >= -500.f) return sheltered;
    const float offshore = rest + .15f * delta;
    if (z <= -2000.f) return offshore;
    const float t = (-z - 500.f) * (1.f / 1500.f);
    return sheltered + (offshore - sheltered) * (t * t * (3.f - 2.f * t));
}
#endif
