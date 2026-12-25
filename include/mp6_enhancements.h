/* The enhancements seam: the one place consumers ask whether an enhancement is
 * on and how far. Enhancements are deliberate improvements over the GameCube
 * and can each be turned off; fixes and portability work aren't switchable,
 * and vsync is a display preference.
 *
 * The six (user-facing table in docs/SETTINGS.md): widescreen, Unlocked FPS,
 * shadow quality, anti-aliasing, SFX voice count (16 or 32), expanded
 * heaps (x1 or x4).
 *
 * Every accessor resolves: its MP6_ENH_* lever, else MP6_ENH_PRESET
 * (vanilla | vanilla-plus | modern), else the launcher's published config,
 * else retail. Automation never publishes, so it is retail unless a lever opts
 * in. A fresh interactive install's Modern default lives in launcher_core.cpp.
 *
 * Presets: Vanilla (exactly the GameCube), Vanilla Plus (4:3 kept, quality
 * raised), Modern (everything, widescreen included). A preset writes all six
 * values; the label is derived from them (mp6_enh_preset_derive, Custom when
 * none match), so config, UI and file can't disagree. The table and derivation
 * are pure, for tools/enh_preset_selftest.c. */
#ifndef MP6_ENHANCEMENTS_H
#define MP6_ENHANCEMENTS_H

#include "mp6_build.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Resolved accessors: cheap, retail until the launcher publishes. They answer
 * the current preference; when it takes effect is the consumer's business
 * (render resources at a frame boundary, voices under the mixer lock, game
 * heaps at restart). */

int mp6_enh_widescreen(void);      /* 0 = fixed 4:3, 1 = dynamic true-wide. LIVE. */
int mp6_enh_unlocked_fps(void);    /* 0 = present == tick, 1 = interpolated presents. LIVE. */
int mp6_enh_shadow_quality(void);  /* shadow-map linear scale: 1 (retail), 2, 4, 8, 16. LIVE. */
/* Windows preferences for the Ray Traced choices in Lighting and Ambient
 * Occlusion. The renderer checks capability and keeps the raster fallbacks. */
int mp6_rt_shadows_enabled(void);
int mp6_rt_shadows_launch_override(void); /* MP6_RT_SHADOWS 0/1, or -1 if unset or invalid. */
void mp6_rt_shadows_set_enabled(int enabled); /* Publish the live launcher preference. */
int mp6_rt_gi_enabled(void); /* Diffuse bounce, gated by Ray Traced lighting. */
int mp6_rt_gi_launch_override(void); /* MP6_RT_GI 0/1, or -1 for the live setting. */
void mp6_rt_gi_set_enabled(int enabled);
int mp6_rt_pbr_enabled(void); /* Metal and roughness response with ray-traced GI. */
int mp6_rt_pbr_launch_override(void);
void mp6_rt_pbr_set_enabled(int enabled);
int mp6_rt_ao_enabled(void);
int mp6_rt_ao_launch_override(void); /* MP6_RT_AO 0/1, or -1 if unset or invalid. */
void mp6_rt_ao_set_enabled(int enabled);
int mp6_enh_aa_mode(void);         /* Mp6EnhAaMode; live with MP6_AURORA_LIVE_AA. */
int mp6_enh_ambient_occlusion(void); /* 0 Off, 1 Subtle, 2 Strong. LIVE; opt-in. */
int mp6_enh_bloom(void);           /* 0 Off, 1 Subtle, 2 Strong. LIVE; Modern only. */
/* Camera effects, one setting: bit 0 depth of field, bit 1 motion blur
 * (Mp6EnhCameraEffects). LIVE; opt-in, every preset leaves them off. */
int mp6_enh_camera_effects(void);
int mp6_enh_depth_of_field(void);  /* 0 / 1, from mp6_enh_camera_effects */
int mp6_enh_motion_blur(void);     /* 0 / 1, from mp6_enh_camera_effects */


/* MP6_AO_AB_PARTS=1 extends the A/B to a knockout cycle: full AO, Off, then
 * AO with one component removed per window, so whole-frame timings price each
 * component on devices without usable GPU timestamps. Variants other than
 * FULL/OFF are measurement-only and may look wrong. */
enum Mp6AoAbVariant {
    MP6_AO_AB_FULL, MP6_AO_AB_OFF, MP6_AO_AB_NO_FOLIAGE, MP6_AO_AB_NO_DECALS,
    MP6_AO_AB_NO_BLUR, MP6_AO_AB_CAP960, MP6_AO_AB_NO_APPLY,
    MP6_AO_AB_NO_PASSES,    /* apply queued, but no depth/GTAO/blur passes */
    MP6_AO_AB_NO_COMPOSITE, /* apply queued and encoded, no composite draw */
    MP6_AO_AB_VARIANTS
};
#define mp6_enh_ao_ab_variant() (-1)

/* 32 (retail) or 16. Applied under the mixer lock. Shrinking retires voices
 * in removed slots; surviving voice handles and slot indices do not move. */
int mp6_enh_sfx_voices(void);

/* 1 (retail) or 4. LATCHED process-wide by src/os/heap_scale.c on first
 * resolve: the host arena reservation and HuMemInitAll run thousands of
 * instructions apart, and an arena sized for one scale under heaps sized for
 * another is unrecoverable. Restart-pending. */
int mp6_enh_heap_scale(void);

/* ---------------------------------------------------------------------
 * Value model.
 * --------------------------------------------------------------------- */

/* Mirrors Mp6AaMode (src/gx/ui/launcher_state.hpp), which is the C++
 * side's own name for the same numbers. launcher_core.cpp static_asserts the
 * two agree, so this header stays consumable by plain C that must not pull in
 * the launcher's C++ headers. */
enum Mp6EnhAaMode {
    MP6_ENH_AA_OFF = 0,
    MP6_ENH_AA_MSAA4X = 1,
    MP6_ENH_AA_FXAA = 2,
    MP6_ENH_AA_SSAA15 = 3,
    MP6_ENH_AA_SSAA2X = 4,
    /* Upscalers (see AuroraUpscaler): FSR 1, then DLSS, XeSS and FSR 3.1+
     * from native-resolution anti-aliasing down to Ultra Performance. */
    MP6_ENH_AA_FSR1_QUALITY = 5,
    MP6_ENH_AA_FSR1_BALANCED = 6,
    MP6_ENH_AA_FSR1_PERFORMANCE = 7,
    MP6_ENH_AA_DLAA = 8,
    MP6_ENH_AA_DLSS_QUALITY = 9,
    MP6_ENH_AA_DLSS_BALANCED = 10,
    MP6_ENH_AA_DLSS_PERFORMANCE = 11,
    MP6_ENH_AA_DLSS_ULTRA_PERFORMANCE = 12,
    MP6_ENH_AA_XESS_NATIVE = 13,
    MP6_ENH_AA_XESS_ULTRA_QUALITY = 14,
    MP6_ENH_AA_XESS_QUALITY = 15,
    MP6_ENH_AA_XESS_BALANCED = 16,
    MP6_ENH_AA_XESS_PERFORMANCE = 17,
    MP6_ENH_AA_XESS_ULTRA_PERFORMANCE = 18,
    MP6_ENH_AA_FSR_NATIVE = 19,
    MP6_ENH_AA_FSR_QUALITY = 20,
    MP6_ENH_AA_FSR_BALANCED = 21,
    MP6_ENH_AA_FSR_PERFORMANCE = 22,
    MP6_ENH_AA_FSR_ULTRA_PERFORMANCE = 23,
    MP6_ENH_AA_LAST = MP6_ENH_AA_FSR_ULTRA_PERFORMANCE
};

enum Mp6EnhCameraEffects {
    MP6_ENH_CAMERA_OFF = 0,
    MP6_ENH_CAMERA_DEPTH_OF_FIELD = 1,
    MP6_ENH_CAMERA_MOTION_BLUR = 2,
    MP6_ENH_CAMERA_BOTH = 3
};

enum Mp6EnhPreset {
    MP6_ENH_PRESET_CUSTOM = 0,
    MP6_ENH_PRESET_VANILLA = 1,
    MP6_ENH_PRESET_VANILLA_PLUS = 2,
    MP6_ENH_PRESET_MODERN = 3,
    /* Modern Plus: Modern with the best picture this device can draw. Its
     * table row carries FXAA; the launcher picks the best full-resolution
     * temporal AA the device has (DLAA, XeSS Native AA, FSR Native AA) when
     * the preset is chosen, and any of those still derives to Modern Plus. */
    MP6_ENH_PRESET_MODERN_PLUS = 4
};

/* The shipped default tier. Changing this one constant changes what a fresh
 * install comes up as, and nothing else -- every other site derives. */
#define MP6_ENH_PRESET_DEFAULT MP6_ENH_PRESET_MODERN

/* Android and web (phones, and the iPhone home-screen app) keep the same four
 * tier names with values tuned for phone GPUs: src/enh/mp6_enhancements.c
 * holds both tables. Tests on a PC set it to 1 to check the phone table. */
#ifndef MP6_ENH_MOBILE_PRESETS
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
#define MP6_ENH_MOBILE_PRESETS 1
#else
#define MP6_ENH_MOBILE_PRESETS 0
#endif
#endif

typedef struct Mp6EnhValues {
    int widescreen;    /* 0 / 1 */
    int unlockedFps;   /* 0 / 1 */
    int shadowQuality; /* 1 / 2 / 4 / 8 / 16 */
    int aa;            /* Mp6EnhAaMode */
    int sfxVoices;     /* 16 / 32 */
    int heapScale;     /* 1 / 4 */
    int ambientOcclusion; /* 0 / 1 / 2; all presets leave it off */
    int bloom;         /* 0 / 1 / 2; Modern (phones: Modern Plus): Subtle */
    int cameraEffects; /* Mp6EnhCameraEffects; all presets leave it off */
} Mp6EnhValues;

/* ---------------------------------------------------------------------
 * Pure preset logic (no config, no environment, no I/O).
 * --------------------------------------------------------------------- */

/* Fills *out with the six values of `preset`. MP6_ENH_PRESET_CUSTOM and any
 * unknown value fill the shipped default tier -- "Custom" names a set of
 * values, it does not carry any of its own. */
void mp6_enh_preset_values(int preset, Mp6EnhValues *out);

/* The picture settings a tier also sets that live outside the enhancements
 * block (launcher config keys video.per_pixel_lighting, video.anisotropy,
 * video.texture_upscale). bestNativeAa: the launcher swaps the tier's FXAA
 * for the best native-resolution temporal AA the GPU has. */
typedef struct Mp6EnhPresetExtras {
    int perPixelLighting; /* 0 / 1 */
    int anisotropy;       /* 1 / 2 / 4 / 8 / 16 */
    int textureUpscale;   /* 1 / 2 */
    int bestNativeAa;     /* 0 / 1 */
} Mp6EnhPresetExtras;

/* Fills *out for `preset` (Custom and unknown values: the default tier). */
void mp6_enh_preset_extras(int preset, Mp6EnhPresetExtras *out);

/* The shipped defaults: mp6_enh_preset_values(MP6_ENH_PRESET_DEFAULT, out). */
void mp6_enh_defaults(Mp6EnhValues *out);

/* The derived label: the tier whose six values *v matches exactly, else
 * MP6_ENH_PRESET_CUSTOM. This is the ONLY way a preset name is ever produced
 * -- the name stored in the config is a write-only convenience. */
int mp6_enh_preset_derive(const Mp6EnhValues *v);

/* Display name ("Vanilla", "Vanilla Plus", "Modern", "Custom"). Never NULL. */
const char *mp6_enh_preset_name(int preset);

/* Parse a stored/typed name back to a preset. Case-insensitive; spaces,
 * hyphens and underscores are interchangeable ("Vanilla Plus" ==
 * "vanilla-plus" == "VANILLA_PLUS"). Unknown text -> MP6_ENH_PRESET_CUSTOM. */
int mp6_enh_preset_from_name(const char *name);

/* Forces every field onto its ladder. An out-of-ladder field is replaced by
 * its RETAIL value, never by a preset value -- the same tolerance the flat
 * config parser has always had for video.shadow_quality / video.aa: garbage
 * degrades to the faithful setting rather than to a guess. */
void mp6_enh_values_sanitize(Mp6EnhValues *v);

/* ---------------------------------------------------------------------
 * The published store. The launcher writes; everything else reads.
 * --------------------------------------------------------------------- */

/* Publish the user's resolved settings. Sanitizes as it stores. Called by the
 * launcher after config load and after every settings change; never called in
 * automation mode, which is what keeps automation at retail. */
void mp6_enh_set_values(const Mp6EnhValues *v);

/* Resolve startup environment overrides once after host arguments are parsed.
 * Hot drawing paths then read the resolved store without getenv/strtol work.
 * set_values still publishes live changes immediately, including overrides.
 * Call again only if a diagnostic changes the process environment at runtime.
 * Before this opt-in call, accessors retain their uncached bootstrap behavior. */
void mp6_enh_cache_environment(void);

/* The currently published values, WITHOUT the environment levers applied --
 * i.e. what the config says, which is what the settings UI must show and
 * write back. Use the accessors above for what the engine should actually do. */
void mp6_enh_get_values(Mp6EnhValues *out);

#ifdef __cplusplus
}
#endif

#endif /* MP6_ENHANCEMENTS_H */
