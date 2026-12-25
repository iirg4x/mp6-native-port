#ifndef MP6_FI_TIMING_H
#define MP6_FI_TIMING_H

#include <stdint.h>

/* The count/spacing policy is only for display-paced presentation. An
 * unlocked immediate/mailbox window runs until its deadline or GPU pressure,
 * not a fixed number of frames (eight previously capped it below 540 FPS). */
#define MP6_FI_PACED_REPLAYS 8
static inline int mp6_fi_replay_limit_reached(int vsync, uint32_t replays)
{
    return vsync && replays >= MP6_FI_PACED_REPLAYS;
}

static inline int64_t mp6_fi_replay_spacing_ns(int vsync, int64_t period_ns)
{
    return vsync && period_ns > 0 ? period_ns / (MP6_FI_PACED_REPLAYS + 1) : 0;
}

/* Two refreshes per tick, showing the native pose and one interpolated
 * pose. Aim to finish the replay halfway between successive native poses.
 * Never request a longer wait when the renderer is close to saturation,
 * the build cost is unknown, or the tick lacks room for a late wakeup. */
static inline int64_t mp6_fi_midpoint_spacing_ns(int64_t period_ns, int64_t surplus_ns,
                                                int64_t lag_ns, int64_t cost_ns, int64_t latency_ns)
{
    const int64_t slot = period_ns / 2;
    if (slot <= 0 || lag_ns <= 0 || cost_ns <= 0 || latency_ns <= 0 ||
        lag_ns > slot / 3 || cost_ns > slot / 3 || latency_ns > slot - slot / 4)
        return 0;
    const int64_t start = slot - lag_ns;
    return surplus_ns >= start && surplus_ns - start >= 1500000 ? start : 0;
}

/* When both displayed frames are replays, the first one may start late
 * enough to crowd the second. Include its measured submission time when
 * aiming for the first refresh. Only ever shorten the original wait. */
static inline int64_t mp6_fi_first_spacing_ns(int64_t period_ns, int64_t spacing_ns,
                                             int64_t lag_ns, int64_t cost_ns)
{
    const int64_t slot = period_ns / 2;
    if (lag_ns <= 0 || cost_ns <= 0 || lag_ns >= slot / 3 || cost_ns >= slot / 3)
        return spacing_ns;
    const int64_t start = slot - lag_ns;
    return start < spacing_ns ? start : spacing_ns;
}

/* The next native pose is at 1. A late replay must leave movement for
 * that presentation, even after a long GPU wait or a missed window. */
static inline double mp6_fi_visible_alpha(double alpha)
{
    return alpha > 0.75 ? 0.75 : alpha;
}

/* A visible tick can predict partway into the following tick. On switching
 * back to interpolated frames, only the interval after that prediction is
 * still new. Share it between the two replays and the next tick boundary.
 * Poses use thousandths of a tick. Leave regular windows alone. */
static inline double mp6_fi_resume_alpha(int64_t remaining, int first, double alpha)
{
    if (remaining >= (first ? 1000 : 667)) return alpha;
    if (remaining <= 1) return 0.0;
    const int64_t step = (remaining + (first ? 2 : 1)) / (first ? 3 : 2);
    const double earliest = (double)(step - remaining) / 1000.0;
    return alpha < earliest ? earliest : alpha;
}

/* Pure deadline predicate shared by the runtime and deterministic self-test.
 * Subtraction is used only after ordering checks, avoiding signed overflow. */
static inline int mp6_fi_deadline_fits(int64_t deadline_ns, int64_t now_ns,
                                       int64_t margin_ns, int64_t budget_ns)
{
    int64_t slack;
    if (deadline_ns < now_ns || margin_ns < 0 || budget_ns < 0) return 0;
    slack = deadline_ns - now_ns;
    if (slack < margin_ns) return 0;
    return slack - margin_ns >= budget_ns;
}

#endif /* MP6_FI_TIMING_H */
