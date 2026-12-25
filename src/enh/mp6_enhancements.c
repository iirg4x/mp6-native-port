/* The enhancements seam (contract in include/mp6_enhancements.h). Only
 * stdlib/string: it links into headless and windowed builds, runs under
 * tools/enh_preset_selftest.c, and is callable before the launcher exists.
 * The store is host state (the running process's settings), so it is carved
 * out of savestates. */

#include "mp6_enhancements.h"

#include <stdlib.h>
#include <string.h>

/* SAVESTATE CARVE-OUT: host-owned statics (the published settings block)
 * must not be captured or restored. Must sit AFTER this TU's own includes and
 * at preprocessor TOP LEVEL (build.py rejects a conditionally-nested include).
 * See mp6_host_section.h. */
#include "mp6_host_section.h"

/* =======================================================================
 * 1. The preset table. PURE data -- the single place the three tiers are
 * spelled out, so the UI, the config defaults, the docs table and the unit
 * test can never drift apart.
 * ======================================================================= */

/* FXAA is the cheap preset default; MSAA/SSAA are explicit choices.
 * Shadow quality 4x is the lowest rung using the offscreen target with mips;
 * 8x/16x are the most likely to hit the HEAP_MODEL step-down, so they are
 * never a default. */
#if MP6_ENH_MOBILE_PRESETS
/* Phones (Android, web). Priced at phone size (2340x1080) per feature, board
 * and m606, on top of widescreen + Unlocked FPS (scratch mobsweep, 2026-11-27):
 * shadow quality 2-16x and texture filtering cost no measurable GPU time,
 * FXAA +15 us (one full-screen read), per-pixel lighting +10-20% of the scene
 * pass, bloom +50 us in 11 extra passes, depth of field +40-50 us in 2-8
 * extra passes plus a depth snapshot. Pass count and full-screen reads are
 * what a phone's tile GPU pays for, and the S22+ at per-pixel + 16x shadows
 * + bloom + camera effects ran 36-75 FPS against 105-112 with none of them.
 * So: Modern keeps 120 Hz in reach (no bloom, no camera effects), Modern Plus
 * adds the picture features that cost a phone the least per look. */
static const Mp6EnhValues kPresetTable[] = {
    /* [0] unused slot for MP6_ENH_PRESET_CUSTOM. */
    { 1, 1, 4, MP6_ENH_AA_FXAA, 32, 4, 0, 0, 0 },
    /* [1] Original -- exactly the GameCube, as on PC. */
    { 0, 0, 1, MP6_ENH_AA_OFF, 32, 1, 0, 0, 0 },
    /* [2] Classic+ -- 4:3, smooth motion, cleaner edges and shadows. */
    { 0, 1, 4, MP6_ENH_AA_FXAA, 32, 4, 0, 0, 0 },
    /* [3] Modern -- wide, smooth, clean edges and shadows; no bloom. */
    { 1, 1, 4, MP6_ENH_AA_FXAA, 32, 4, 0, 0, 0 },
    /* [4] Modern Plus -- Modern with sharper shadows and subtle bloom (the
     * compact phone chain). The launcher adds per-pixel lighting, 4x
     * anisotropic filtering and 2x 2D art upscaling. No depth of field. */
    { 1, 1, 8, MP6_ENH_AA_FXAA, 32, 4, 0, 1, 0 },
};

static const Mp6EnhPresetExtras kPresetExtras[] = {
    { 0, 1, 1, 0 }, /* [0] = the default tier, Modern */
    { 0, 1, 1, 0 },
    { 0, 1, 1, 0 },
    { 0, 1, 1, 0 },
    { 1, 4, 2, 0 },
};
#else
static const Mp6EnhValues kPresetTable[] = {
    /* [0] unused slot for MP6_ENH_PRESET_CUSTOM -- Custom carries no values
     * of its own; asking for it yields the shipped default tier. */
    { 0, 0, 1, MP6_ENH_AA_OFF, 32, 1, 0, 0, 0 },
    /* [1] MP6_ENH_PRESET_VANILLA -- exactly the GameCube. */
    { 0, 0, 1, MP6_ENH_AA_OFF, 32, 1, 0, 0, 0 },
    /* [2] MP6_ENH_PRESET_VANILLA_PLUS -- the GameCube, smooth and clean:
     * authored 4:3 composition preserved, technical quality raised. */
    { 0, 1, 4, MP6_ENH_AA_FXAA, 32, 4, 0, 0, 0 },
    /* [3] MP6_ENH_PRESET_MODERN -- full modern presentation, with a subtle
     * bloom (highlights only; the rest of the picture keeps its colours). */
    { 1, 1, 4, MP6_ENH_AA_FXAA, 32, 4, 0, 1, 0 },
    /* [4] MP6_ENH_PRESET_MODERN_PLUS -- Modern with the sharpest shadows and
     * depth of field. The launcher also turns on per-pixel lighting, 16x
     * anisotropic filtering and 2x 2D art upscaling, and swaps FXAA for the
     * best native-resolution temporal AA the GPU offers. */
    { 1, 1, 16, MP6_ENH_AA_FXAA, 32, 4, 0, 1, MP6_ENH_CAMERA_DEPTH_OF_FIELD },
};

static const Mp6EnhPresetExtras kPresetExtras[] = {
    { 0, 1, 1, 0 }, /* [0] = the default tier, Modern */
    { 0, 1, 1, 0 },
    { 0, 1, 1, 0 },
    { 0, 1, 1, 0 },
    { 1, 16, 2, 1 },
};
#endif

#define MP6_ENH_PRESET_COUNT ((int)(sizeof(kPresetTable) / sizeof(kPresetTable[0])))
typedef char mp6_enh_extras_rows_match[
    sizeof(kPresetExtras) / sizeof(kPresetExtras[0]) == sizeof(kPresetTable) / sizeof(kPresetTable[0]) ? 1 : -1];

void mp6_enh_preset_extras(int preset, Mp6EnhPresetExtras *out)
{
    if (out == NULL) {
        return;
    }
    if (preset <= MP6_ENH_PRESET_CUSTOM || preset >= MP6_ENH_PRESET_COUNT) {
        preset = MP6_ENH_PRESET_DEFAULT;
    }
    *out = kPresetExtras[preset];
}

void mp6_enh_preset_values(int preset, Mp6EnhValues *out)
{
    if (out == NULL) {
        return;
    }
    if (preset <= MP6_ENH_PRESET_CUSTOM || preset >= MP6_ENH_PRESET_COUNT) {
        preset = MP6_ENH_PRESET_DEFAULT;
    }
    *out = kPresetTable[preset];
}

void mp6_enh_defaults(Mp6EnhValues *out)
{
    mp6_enh_preset_values(MP6_ENH_PRESET_DEFAULT, out);
}

/* Modern Plus takes whichever native-resolution AA the device has. */
static int enh_modern_plus_aa(int aa)
{
    return aa == MP6_ENH_AA_FXAA || aa == MP6_ENH_AA_DLAA || aa == MP6_ENH_AA_XESS_NATIVE ||
           aa == MP6_ENH_AA_FSR_NATIVE;
}

static int enh_values_equal(const Mp6EnhValues *a, const Mp6EnhValues *b)
{
    return a->widescreen == b->widescreen && a->unlockedFps == b->unlockedFps &&
           a->shadowQuality == b->shadowQuality && a->aa == b->aa &&
           a->sfxVoices == b->sfxVoices && a->heapScale == b->heapScale &&
           a->ambientOcclusion == b->ambientOcclusion && a->bloom == b->bloom &&
           a->cameraEffects == b->cameraEffects;
}

int mp6_enh_preset_derive(const Mp6EnhValues *v)
{
    Mp6EnhValues probe;
    int preset;
    if (v == NULL) {
        return MP6_ENH_PRESET_CUSTOM;
    }
    /* Compare against the SANITIZED value set: a config carrying
     * shadow_quality 7 is not "Vanilla plus a weird shadow setting", it is a
     * config whose shadow setting degraded to retail -- and the label must
     * describe what the engine will actually do. */
    probe = *v;
    mp6_enh_values_sanitize(&probe);
    for (preset = MP6_ENH_PRESET_CUSTOM + 1; preset < MP6_ENH_PRESET_COUNT; ++preset) {
        Mp6EnhValues tier = kPresetTable[preset];
        if (preset == MP6_ENH_PRESET_MODERN_PLUS && enh_modern_plus_aa(probe.aa)) {
            tier.aa = probe.aa;
        }
        if (enh_values_equal(&probe, &tier)) {
            return preset;
        }
    }
    return MP6_ENH_PRESET_CUSTOM;
}

const char *mp6_enh_preset_name(int preset)
{
    switch (preset) {
        case MP6_ENH_PRESET_VANILLA:
            return "Vanilla";
        case MP6_ENH_PRESET_VANILLA_PLUS:
            return "Vanilla Plus";
        case MP6_ENH_PRESET_MODERN:
            return "Modern";
        case MP6_ENH_PRESET_MODERN_PLUS:
            return "Modern Plus";
        default:
            return "Custom";
    }
}

/* Lowercases and folds '-'/'_'/' ' to a single space so the three spellings a
 * user, a config writer and a docs table naturally produce all parse the
 * same. Truncation is fine: any name longer than the buffer cannot match. */
static void enh_normalize_name(const char *name, char *out, size_t n)
{
    size_t w = 0;
    size_t i;
    if (n == 0) {
        return;
    }
    for (i = 0; name[i] != '\0' && w + 1 < n; ++i) {
        char c = name[i];
        if (c == '-' || c == '_') {
            c = ' ';
        }
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        /* collapse runs of separators, and drop a leading one */
        if (c == ' ' && (w == 0 || out[w - 1] == ' ')) {
            continue;
        }
        out[w++] = c;
    }
    while (w > 0 && out[w - 1] == ' ') {
        --w; /* drop a trailing separator */
    }
    out[w] = '\0';
}

int mp6_enh_preset_from_name(const char *name)
{
    char norm[32];
    if (name == NULL) {
        return MP6_ENH_PRESET_CUSTOM;
    }
    enh_normalize_name(name, norm, sizeof(norm));
    if (strcmp(norm, "vanilla") == 0) {
        return MP6_ENH_PRESET_VANILLA;
    }
    if (strcmp(norm, "vanilla plus") == 0) {
        return MP6_ENH_PRESET_VANILLA_PLUS;
    }
    if (strcmp(norm, "modern") == 0) {
        return MP6_ENH_PRESET_MODERN;
    }
    if (strcmp(norm, "modern plus") == 0 || strcmp(norm, "modern+") == 0) {
        return MP6_ENH_PRESET_MODERN_PLUS;
    }
    return MP6_ENH_PRESET_CUSTOM;
}

void mp6_enh_values_sanitize(Mp6EnhValues *v)
{
    if (v == NULL) {
        return;
    }
    v->widescreen = v->widescreen ? 1 : 0;
    v->unlockedFps = v->unlockedFps ? 1 : 0;
    if (v->ambientOcclusion < 0 || v->ambientOcclusion > 2) {
        v->ambientOcclusion = 0;
    }
    if (v->bloom < 0 || v->bloom > 2) {
        v->bloom = 0; /* retail */
    }
    if (v->cameraEffects < MP6_ENH_CAMERA_OFF || v->cameraEffects > MP6_ENH_CAMERA_BOTH) {
        v->cameraEffects = MP6_ENH_CAMERA_OFF; /* retail */
    }
    if (v->shadowQuality != 1 && v->shadowQuality != 2 && v->shadowQuality != 4 &&
        v->shadowQuality != 8 && v->shadowQuality != 16) {
        v->shadowQuality = 1; /* retail */
    }
    if (v->aa < MP6_ENH_AA_OFF || v->aa > MP6_ENH_AA_LAST) {
        v->aa = MP6_ENH_AA_OFF; /* retail */
    }
    if (v->sfxVoices != 16 && v->sfxVoices != 32) {
        v->sfxVoices = 32; /* GP6E01 MSM_INFO.sfx */
    }
    if (v->heapScale != 1 && v->heapScale != 4) {
        v->heapScale = 1; /* retail */
    }
}

/* =======================================================================
 * 2. The published store.
 *
 * Starts at retail: headless and automation never call mp6_enh_set_values(),
 * so they see exactly the GameCube. The launcher's Modern default is a config
 * default (launcher_core.cpp).
 * ======================================================================= */

static Mp6EnhValues g_enh = { 0, 0, 1, MP6_ENH_AA_OFF, 32, 1, 0, 0, 0 };
static Mp6EnhValues g_resolved;
static int g_resolvedValid;
#ifdef _WIN32
static int g_rtShadowsEnabled;
static int g_rtShadowsOverride;
static int g_rtGiEnabled;
static int g_rtGiOverride;
static int g_rtPbrEnabled;
static int g_rtPbrOverride;
static int g_rtAoEnabled;
static int g_rtAoOverride;
#endif

void mp6_enh_set_values(const Mp6EnhValues *v)
{
    if (v == NULL) {
        return;
    }
    g_enh = *v;
    mp6_enh_values_sanitize(&g_enh);
    if (g_resolvedValid) mp6_enh_cache_environment();
}

void mp6_enh_get_values(Mp6EnhValues *out)
{
    if (out != NULL) {
        *out = g_enh;
    }
}

/* =======================================================================
 * 3. Environment levers.
 *
 * Cached once the host has parsed startup arguments (draw hooks call these
 * thousands of times per frame); uncached before that and in tests. An empty
 * value counts as unset.
 * ======================================================================= */

static const char *enh_env(const char *name)
{
    const char *v = getenv(name);
    return (v != NULL && v[0] != '\0') ? v : NULL;
}

/* The base every accessor falls back to: MP6_ENH_PRESET when it names a real
 * tier, else whatever the launcher published (retail when it published
 * nothing). */
static void enh_base(Mp6EnhValues *out)
{
    const char *presetEnv = enh_env("MP6_ENH_PRESET");
    if (presetEnv != NULL) {
        const int preset = mp6_enh_preset_from_name(presetEnv);
        if (preset != MP6_ENH_PRESET_CUSTOM) {
            mp6_enh_preset_values(preset, out);
            return;
        }
    }
    *out = g_enh;
}

/* Reads an integer lever. Returns 1 and writes *out when the variable is set
 * to a decimal integer, else 0. A set-but-unparseable lever is IGNORED rather
 * than treated as zero -- "MP6_ENH_SFX_VOICES=lots" must not silently mean
 * "retail". */
static int enh_env_int(const char *name, int *out)
{
    const char *v = enh_env(name);
    char *end = NULL;
    long parsed;
    if (v == NULL) {
        return 0;
    }
    parsed = strtol(v, &end, 10);
    if (end == v || end == NULL || *end != '\0') {
        return 0;
    }
    *out = (int)parsed;
    return 1;
}

/* Boolean levers accept 0/1 (and any other integer as "on", matching
 * MP6_WIDESCREEN's existing "any value that is not 0" reading). */
static int enh_env_bool(const char *name, int *out)
{
    int raw;
    if (!enh_env_int(name, &raw)) {
        return 0;
    }
    *out = raw != 0;
    return 1;
}

int mp6_enh_widescreen(void)
{
    if (g_resolvedValid) return g_resolved.widescreen;
    Mp6EnhValues v;
    int lever;
    if (enh_env_bool("MP6_ENH_WIDESCREEN", &lever)) {
        return lever;
    }
    enh_base(&v);
    return v.widescreen ? 1 : 0;
}

int mp6_enh_unlocked_fps(void)
{
    if (g_resolvedValid) return g_resolved.unlockedFps;
    Mp6EnhValues v;
    int lever;
    if (enh_env_bool("MP6_ENH_UNLOCKED_FPS", &lever)) {
        return lever;
    }
    enh_base(&v);
    return v.unlockedFps ? 1 : 0;
}

int mp6_enh_shadow_quality(void)
{
    if (g_resolvedValid) return g_resolved.shadowQuality;
    Mp6EnhValues v;
    enh_base(&v);
    /* An off-ladder lever degrades to retail exactly like an off-ladder
     * config value would -- the sanitize below is the one ladder. */
    (void)enh_env_int("MP6_ENH_SHADOW_QUALITY", &v.shadowQuality);
    mp6_enh_values_sanitize(&v);
    return v.shadowQuality;
}

#ifdef _WIN32
static int rt_env_override(const char *name)
{
    const char *value = enh_env(name);
    if (value != NULL && value[1] == '\0' && (value[0] == '0' || value[0] == '1')) {
        return value[0] - '0';
    }
    return -1;
}
#endif

int mp6_rt_shadows_launch_override(void)
{
#ifdef _WIN32
    return g_resolvedValid ? g_rtShadowsOverride : rt_env_override("MP6_RT_SHADOWS");
#else
    return -1;
#endif
}

void mp6_rt_shadows_set_enabled(int enabled)
{
#ifdef _WIN32
    g_rtShadowsEnabled = enabled != 0;
#else
    (void)enabled;
#endif
}

int mp6_rt_shadows_enabled(void)
{
#ifdef _WIN32
    const int launchOverride = mp6_rt_shadows_launch_override();
    return launchOverride >= 0 ? launchOverride : g_rtShadowsEnabled;
#else
    return 0;
#endif
}

int mp6_rt_gi_launch_override(void)
{
#ifdef _WIN32
    return g_resolvedValid ? g_rtGiOverride : rt_env_override("MP6_RT_GI");
#else
    return -1;
#endif
}

void mp6_rt_gi_set_enabled(int enabled)
{
#ifdef _WIN32
    g_rtGiEnabled = enabled != 0;
#else
    (void)enabled;
#endif
}

int mp6_rt_gi_enabled(void)
{
#ifdef _WIN32
    const int launchOverride = mp6_rt_gi_launch_override();
    return mp6_rt_shadows_enabled() && (launchOverride >= 0 ? launchOverride : g_rtGiEnabled);
#else
    return 0;
#endif
}

int mp6_rt_pbr_launch_override(void)
{
#ifdef _WIN32
    return g_resolvedValid ? g_rtPbrOverride : rt_env_override("MP6_RT_PBR");
#else
    return -1;
#endif
}

void mp6_rt_pbr_set_enabled(int enabled)
{
#ifdef _WIN32
    g_rtPbrEnabled = enabled != 0;
#else
    (void)enabled;
#endif
}

int mp6_rt_pbr_enabled(void)
{
#ifdef _WIN32
    const int launchOverride = mp6_rt_pbr_launch_override();
    return mp6_rt_gi_enabled() && (launchOverride >= 0 ? launchOverride : g_rtPbrEnabled);
#else
    return 0;
#endif
}

int mp6_rt_ao_launch_override(void)
{
#ifdef _WIN32
    return g_resolvedValid ? g_rtAoOverride : rt_env_override("MP6_RT_AO");
#else
    return -1;
#endif
}

void mp6_rt_ao_set_enabled(int enabled)
{
#ifdef _WIN32
    g_rtAoEnabled = enabled != 0;
#else
    (void)enabled;
#endif
}

int mp6_rt_ao_enabled(void)
{
#ifdef _WIN32
    const int launchOverride = mp6_rt_ao_launch_override();
    return launchOverride >= 0 ? launchOverride : g_rtAoEnabled;
#else
    return 0;
#endif
}

int mp6_enh_aa_mode(void)
{
    if (g_resolvedValid) return g_resolved.aa;
    Mp6EnhValues v;
    enh_base(&v);
    (void)enh_env_int("MP6_ENH_AA", &v.aa);
    mp6_enh_values_sanitize(&v);
    return v.aa;
}

int mp6_enh_sfx_voices(void)
{
    if (g_resolvedValid) return g_resolved.sfxVoices;
    Mp6EnhValues v;
    enh_base(&v);
    (void)enh_env_int("MP6_ENH_SFX_VOICES", &v.sfxVoices);
    mp6_enh_values_sanitize(&v);
    return v.sfxVoices;
}


static int enh_configured_ambient_occlusion(void)
{
    Mp6EnhValues v;
    if (g_resolvedValid) return g_resolved.ambientOcclusion;
    enh_base(&v);
    (void)enh_env_int("MP6_ENH_AMBIENT_OCCLUSION", &v.ambientOcclusion);
    mp6_enh_values_sanitize(&v);
    return v.ambientOcclusion;
}


int mp6_enh_ambient_occlusion(void)
{
    return enh_configured_ambient_occlusion();
}

int mp6_enh_bloom(void)
{
    if (g_resolvedValid) return g_resolved.bloom;
    Mp6EnhValues v;
    enh_base(&v);
    (void)enh_env_int("MP6_ENH_BLOOM", &v.bloom);
    mp6_enh_values_sanitize(&v);
    return v.bloom;
}

int mp6_enh_camera_effects(void)
{
    if (g_resolvedValid) return g_resolved.cameraEffects;
    Mp6EnhValues v;
    enh_base(&v);
    (void)enh_env_int("MP6_ENH_CAMERA_EFFECTS", &v.cameraEffects);
    mp6_enh_values_sanitize(&v);
    return v.cameraEffects;
}

int mp6_enh_depth_of_field(void)
{
    return (mp6_enh_camera_effects() & MP6_ENH_CAMERA_DEPTH_OF_FIELD) != 0;
}

int mp6_enh_motion_blur(void)
{
#ifdef __EMSCRIPTEN__
    /* Motion vectors double the GX pipeline variants: the board went from
     * ~370 to ~510 live pipelines in the iPhone gate, past where Safari's GPU
     * process dies (~500). The web build offers depth of field only. */
    return 0;
#endif
    return (mp6_enh_camera_effects() & MP6_ENH_CAMERA_MOTION_BLUR) != 0;
}

int mp6_enh_heap_scale(void)
{
#ifdef __EMSCRIPTEN__
    /* The browser build always runs the retail heaps: Extra Memory's 550 MB
     * arena (with the GPU's share) is more than iOS lets a page keep, and
     * Safari silently kills the page at the next spike -- pausing a board
     * was enough. Mobile presets that ask for it get x1. */
    return 1;
#endif
    if (g_resolvedValid) return g_resolved.heapScale;
    Mp6EnhValues v;
    enh_base(&v);
    (void)enh_env_int("MP6_ENH_HEAP_SCALE", &v.heapScale);
    mp6_enh_values_sanitize(&v);
    return v.heapScale;
}

void mp6_enh_cache_environment(void)
{
    g_resolvedValid = 0;
#ifdef _WIN32
    g_rtShadowsOverride = rt_env_override("MP6_RT_SHADOWS");
    g_rtGiOverride = rt_env_override("MP6_RT_GI");
    g_rtPbrOverride = rt_env_override("MP6_RT_PBR");
    g_rtAoOverride = rt_env_override("MP6_RT_AO");
#endif
    g_resolved.widescreen = mp6_enh_widescreen();
    g_resolved.unlockedFps = mp6_enh_unlocked_fps();
    g_resolved.shadowQuality = mp6_enh_shadow_quality();
    g_resolved.aa = mp6_enh_aa_mode();
    g_resolved.sfxVoices = mp6_enh_sfx_voices();
    g_resolved.heapScale = mp6_enh_heap_scale();
    /* The setting itself, never an A/B window's override. */
    g_resolved.ambientOcclusion = enh_configured_ambient_occlusion();
    g_resolved.bloom = mp6_enh_bloom();
    g_resolved.cameraEffects = mp6_enh_camera_effects();
    g_resolvedValid = 1;
}
