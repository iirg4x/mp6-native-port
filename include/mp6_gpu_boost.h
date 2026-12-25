/* MP6 native port -- "GPU boost test": app-side levers that may make an
 * Android device run the GPU (and the render threads' CPUs) faster while
 * Unlocked FPS asks for more frames than the system's governor sizes the
 * clocks for. Each lever is one bit, all default off, so they can be A/B
 * tested one set at a time on a device (src/android/adpf_hint.c does the work;
 * every other platform ignores the mask).
 *
 * Selected by MP6_GPU_BOOST (wins when set) or, in dev builds only, by
 * Settings > Picture > Motion > GPU Boost Test (video.gpu_boost_test, a preset
 * index). MP6_GPU_BOOST takes a preset letter (A..G), a number (the bit mask,
 * decimal or 0x hex) or lever names joined by ',' or '+' (the names below).
 * The active mask is logged with the tag [MP6-GPU-BOOST] and written into
 * performance captures as gpu_boost=<mask>. */
#ifndef MP6_GPU_BOOST_H
#define MP6_GPU_BOOST_H

#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    /* ADPF session (API 33) over the render worker and the frame thread, target
     * = the frame time asked for (uncapped: half the refresh period; paced:
     * the refresh period; Unlocked FPS off: no session work), reporting the
     * measured time per frame once per tick. */
    MP6_GPU_BOOST_SESSION = 1u << 0,
    /* ...reported through APerformanceHint_reportActualWorkDuration2 (API 35)
     * with the GPU's own time per frame (Aurora's GPU timestamps). */
    MP6_GPU_BOOST_GPU_DURATION = 1u << 1,
    /* APerformanceHint_setPreferPowerEfficiency(false) (API 35) on every hint
     * session (the documented default is already false). */
    MP6_GPU_BOOST_NO_POWER_EFFICIENCY = 1u << 2,
    /* The render session is created as a graphics pipeline session bound to
     * the game's window (ASessionCreationConfig, API 36). */
    MP6_GPU_BOOST_PIPELINE = 1u << 3,
    /* APerformanceHint_notifyWorkloadIncrease(cpu, gpu) (API 36) when frames
     * fall short of the target and the GPU is the limit; notifyWorkloadReset
     * when that ends. */
    MP6_GPU_BOOST_NOTIFY = 1u << 4,
    /* ...and the increase again every second while it lasts (the system's
     * rate limiter may refuse; the refusals are counted). */
    MP6_GPU_BOOST_NOTIFY_REPEAT = 1u << 5,
    /* GameManager.setGameState(GameState(false, MODE_GAMEPLAY_UNINTERRUPTIBLE))
     * (API 33) while Unlocked FPS runs, MODE_NONE otherwise. */
    MP6_GPU_BOOST_GAME_STATE = 1u << 6,
    /* Experiment only: GameState isLoading = true while the GPU is the limit,
     * which the platform forwards to the power HAL as Mode.GAME_LOADING. */
    MP6_GPU_BOOST_LOADING_STATE = 1u << 7,
    /* Graphics pipeline session with automatic GPU timing (API 36,
     * ASessionCreationConfig_setUseAutoTiming(cpu false, gpu true)). */
    MP6_GPU_BOOST_AUTO_GPU_TIMING = 1u << 8,
    MP6_GPU_BOOST_ALL = (1u << 9) - 1u
};

/* The settings presets: index 0 is Off, then A, B, C, ... */
#define MP6_GPU_BOOST_PRESET_COUNT 8

static inline unsigned mp6_gpu_boost_preset_mask(int preset)
{
    const unsigned api33 = MP6_GPU_BOOST_SESSION;
    const unsigned api35 = api33 | MP6_GPU_BOOST_GPU_DURATION | MP6_GPU_BOOST_NO_POWER_EFFICIENCY;
    const unsigned api36 = api35 | MP6_GPU_BOOST_PIPELINE | MP6_GPU_BOOST_NOTIFY;
    switch (preset) {
    case 1: return api33; /* A: CPU-side ADPF render session (API 33) */
    case 2: return api35; /* B: A + GPU durations + no power efficiency (API 35) */
    case 3: return api36; /* C: B as a graphics pipeline session + workload increase hints (API 36) */
    case 4: /* D: C + automatic GPU timing + repeated increase hints (API 36) */
        return api36 | MP6_GPU_BOOST_NOTIFY_REPEAT | MP6_GPU_BOOST_AUTO_GPU_TIMING;
    case 5: return MP6_GPU_BOOST_GAME_STATE; /* E: game state "gameplay" only (API 33) */
    case 6: /* F: E + the loading flag while the GPU is the limit (experiment) */
        return MP6_GPU_BOOST_GAME_STATE | MP6_GPU_BOOST_LOADING_STATE;
    case 7: return MP6_GPU_BOOST_ALL; /* G: everything */
    default: return 0u;
    }
}

/* "Off", "A", "B", ... */
static inline const char *mp6_gpu_boost_preset_name(int preset)
{
    static const char *const names[MP6_GPU_BOOST_PRESET_COUNT] = { "Off", "A", "B", "C", "D", "E", "F", "G" };
    return (preset > 0 && preset < MP6_GPU_BOOST_PRESET_COUNT) ? names[preset] : names[0];
}

/* MP6_GPU_BOOST's value to a lever mask; returns 0 on an empty or unknown
 * value (unknown names are skipped). */
static inline unsigned mp6_gpu_boost_parse(const char *text)
{
    unsigned mask = 0;
    if (text == NULL || text[0] == '\0') return 0;
    if (((text[0] >= 'A' && text[0] <= 'G') || (text[0] >= 'a' && text[0] <= 'g')) && text[1] == '\0') {
        const int letter = (text[0] >= 'a') ? text[0] - 'a' : text[0] - 'A';
        return mp6_gpu_boost_preset_mask(letter + 1);
    }
    if (text[0] >= '0' && text[0] <= '9') {
        char *end = NULL;
        const unsigned long v = strtoul(text, &end, 0);
        return (end != NULL && *end == '\0') ? (unsigned)v & MP6_GPU_BOOST_ALL : 0u;
    }
    while (*text != '\0') {
        /* Lever names, in bit order. */
        static const char *const names[] = {
            "session", "gpu", "noeff", "pipeline", "notify", "repeat", "state", "loading", "auto",
        };
        size_t len = strcspn(text, ",+");
        size_t i;
        for (i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            if (strlen(names[i]) == len && strncmp(text, names[i], len) == 0)
                mask |= 1u << i;
        }
        text += len;
        if (*text != '\0') ++text;
    }
    return mask;
}

/* The lever mask in effect: MP6_GPU_BOOST when set, else the dev-build
 * setting (always 0 in release builds). Cheap; any thread
 * (src/gx/ui/launcher_core.cpp). */
unsigned mp6_gpu_boost_mask(void);

/* Android (src/android/adpf_hint.c): once per tick from the game thread.
 * unlocked: Unlocked FPS is presenting frames between ticks. */
void mp6_gpu_boost_tick(int unlocked, int64_t tickPeriodNs);
/* Android: 1 while a lever needs Aurora's live GPU timestamps. */
int mp6_gpu_boost_wants_gpu_stats(void);

#ifdef __cplusplus
}
#endif

#endif /* MP6_GPU_BOOST_H */
