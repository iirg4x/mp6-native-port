/* Launcher core: everything except drawing.
 *   1. the mp6_config.json model (keys, defaults, tolerant parser, save on change)
 *   2. mp6_launcher_decide_mode()'s automation table (see below)
 *   3. live settings (window, volume) and boot-time game settings
 *   4. the wordmark decoded at runtime from the user's own disc
 *   5. the pre-boot menu loop and the in-game overlay hook
 * The menu is partyboard's RmlUi UI adapted into src/gx/ui/
 * (docs/PARTYBOARD_PROVENANCE.md). */

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/rmlui.hpp> /* register_texture_provider (AURORA_ENABLE_RMLUI) */
#include <SDL3/SDL.h>
#include <zlib.h> /* title.bin entry inflate (same zlib-ng build game/decode.c links) */

#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "launcher_state.hpp"
#include "launcher_hsf_safe.h"
#include "overlay.hpp"
#include "prelaunch.hpp"
#include "settings.hpp" /* the persistent in-game menu instance (section 9) */
#include "storybook_art_data.hpp" /* the storybook sprite list, for the early decode */
#include "console.hpp"  /* the persistent, hidden dev-console instance (section 9) */
#include "ui.hpp"
#include "../../audio/menu_music.hpp"
#include "../../audio/menu_sfx.hpp"
#include "../../audio/mp6_audio_out.h"

extern "C" {
#include "host.h" /* mp6_host_monotonic_ns / mp6_host_sleep_ns / mp6_host_save_dir */
#include "mp6_disc_art.h"
#include "mp6_json.h" /* strict, complete JSON lexical validation */
#include "mp6_path.h" /* checked operational path copy/join */
#include "mp6_particle_hull.h" /* mp6_particle_hull_note_anisotropy */
#include "mp6_utf8_file.h" /* Windows UTF-8 config/content files */
#include "mp6_savestate.h" /* in-game menu: savestate result toasts (section 9) */
#include "mp6_minigame.h"
#include "mp6_mods.h" /* game.unlock_all -> the Unlock All mod store */
#include "mp6_mic.h"        /* game.microphone -> the GameCube Mic store */
#include "mp6_mods.h" /* game.quick_play -> the Quick Party mod store */
#include "mp6_console.h"   /* dev console: the one availability grant (section 9) */
#include "mp6_enhancements.h" /* the Enhancements seam: preset table + published store */
#include "mp6_ambient_occlusion.h"
#include "mp6_scene_post.h"

/* The live-output seam (aurora_bridge.c section 2b): the VSync row's immediate
 * apply, and the pre-boot menu loop's own cross-output follow hook. The event
 * observer is SDL-typed so it is NOT in that header -- see the header's own
 * note on why it stays declaration-only for the headless build. */
#include "mp6_display.h"
void mp6_display_note_sdl_event(const SDL_Event *ev);
#include "mp6_gpu_boost.h" /* video.gpu_boost_test -> the GPU Boost Test levers */

/* Savestate carve-out; after this TU's headers (see mp6_host_section.h). */
#include "mp6_host_section.h"

/* Additive hooks in existing platform files (see their own comments). Kept
 * as narrow declarations here so this Aurora-header TU never imports the
 * decomp's competing dolphin.h universe. */
int mp6_dvd_set_root_override(const char *filesRoot, const char *fstPath);
int mp6_dvd_probe_root(char *filesRootOut, size_t n);
void mp6_dvd_rescan_root(void);
int mp6_dvd_validate_disc_root(const char *discRoot, char *err, size_t errn);
int mp6_import_recover_disc_root(const char *destDiscRoot);
void mp6_msm_set_user_gains(float music, float sfx);                        /* src/audio/msm_bridge.c */
void mp6_audio_set_master_gain(float gain);                                 /* src/audio/audio_out_sdl.c */
#ifdef __ANDROID__
const char *SDL_GetAndroidExternalStoragePath(void);
const char *SDL_GetAndroidInternalStoragePath(void);
#endif
}

#ifndef MP6_PORT_VERSION
#define MP6_PORT_VERSION "dev"
#endif

/* =======================================================================
 * 1. Config model.
 * ======================================================================= */

static Mp6LauncherConfig g_cfg;
static int g_launcherMode; /* config loaded + settings apply (interactive-style launch) */
static char g_configPath[1024];
static char g_saveDirAbs[1024];

/* The Enhancements seam (include/mp6_enhancements.h) names the same six
 * settings this config carries, and names the AA modes with its own plain-C
 * enum so non-C++ consumers never have to include launcher_state.hpp. There is
 * exactly one set of numbers; assert it here rather than trusting a comment. */
static_assert((int)MP6_ENH_AA_OFF == (int)MP6_AA_OFF, "AA enum drift");
static_assert((int)MP6_ENH_AA_MSAA4X == (int)MP6_AA_MSAA4X, "AA enum drift");
static_assert((int)MP6_ENH_AA_FXAA == (int)MP6_AA_FXAA, "AA enum drift");
static_assert((int)MP6_ENH_AA_SSAA15 == (int)MP6_AA_SSAA15, "AA enum drift");
static_assert((int)MP6_ENH_AA_SSAA2X == (int)MP6_AA_SSAA2X, "AA enum drift");
static_assert((int)MP6_ENH_AA_FSR1_QUALITY == (int)MP6_AA_UPSCALER_FIRST, "AA enum drift");
static_assert((int)MP6_ENH_AA_LAST == (int)MP6_AA_UPSCALER_LAST, "AA enum drift");

/* The upscaler modes of the AA selector, as Aurora names them. */
struct Mp6UpscalerMode {
    int aa;
    AuroraUpscaler kind;
    AuroraUpscaleQuality quality;
};
static constexpr Mp6UpscalerMode kUpscalerModes[] = {
    { MP6_ENH_AA_FSR1_QUALITY, AURORA_UPSCALER_FSR1, AURORA_UPSCALE_QUALITY },
    { MP6_ENH_AA_FSR1_BALANCED, AURORA_UPSCALER_FSR1, AURORA_UPSCALE_BALANCED },
    { MP6_ENH_AA_FSR1_PERFORMANCE, AURORA_UPSCALER_FSR1, AURORA_UPSCALE_PERFORMANCE },
    { MP6_ENH_AA_DLAA, AURORA_UPSCALER_DLSS, AURORA_UPSCALE_NATIVE },
    { MP6_ENH_AA_DLSS_QUALITY, AURORA_UPSCALER_DLSS, AURORA_UPSCALE_QUALITY },
    { MP6_ENH_AA_DLSS_BALANCED, AURORA_UPSCALER_DLSS, AURORA_UPSCALE_BALANCED },
    { MP6_ENH_AA_DLSS_PERFORMANCE, AURORA_UPSCALER_DLSS, AURORA_UPSCALE_PERFORMANCE },
    { MP6_ENH_AA_DLSS_ULTRA_PERFORMANCE, AURORA_UPSCALER_DLSS, AURORA_UPSCALE_ULTRA_PERFORMANCE },
    { MP6_ENH_AA_XESS_NATIVE, AURORA_UPSCALER_XESS, AURORA_UPSCALE_NATIVE },
    { MP6_ENH_AA_XESS_ULTRA_QUALITY, AURORA_UPSCALER_XESS, AURORA_UPSCALE_ULTRA_QUALITY },
    { MP6_ENH_AA_XESS_QUALITY, AURORA_UPSCALER_XESS, AURORA_UPSCALE_QUALITY },
    { MP6_ENH_AA_XESS_BALANCED, AURORA_UPSCALER_XESS, AURORA_UPSCALE_BALANCED },
    { MP6_ENH_AA_XESS_PERFORMANCE, AURORA_UPSCALER_XESS, AURORA_UPSCALE_PERFORMANCE },
    { MP6_ENH_AA_XESS_ULTRA_PERFORMANCE, AURORA_UPSCALER_XESS, AURORA_UPSCALE_ULTRA_PERFORMANCE },
    { MP6_ENH_AA_FSR_NATIVE, AURORA_UPSCALER_FSR, AURORA_UPSCALE_NATIVE },
    { MP6_ENH_AA_FSR_QUALITY, AURORA_UPSCALER_FSR, AURORA_UPSCALE_QUALITY },
    { MP6_ENH_AA_FSR_BALANCED, AURORA_UPSCALER_FSR, AURORA_UPSCALE_BALANCED },
    { MP6_ENH_AA_FSR_PERFORMANCE, AURORA_UPSCALER_FSR, AURORA_UPSCALE_PERFORMANCE },
    { MP6_ENH_AA_FSR_ULTRA_PERFORMANCE, AURORA_UPSCALER_FSR, AURORA_UPSCALE_ULTRA_PERFORMANCE },
};
static_assert(sizeof(kUpscalerModes) / sizeof(kUpscalerModes[0]) ==
              MP6_AA_UPSCALER_LAST - MP6_AA_UPSCALER_FIRST + 1, "every upscaler mode is mapped");

/* 1 and the Aurora upscaler for an upscaler mode of the AA selector, else 0. */
extern "C" int mp6_aa_upscaler(int aa, AuroraUpscaler *kind, AuroraUpscaleQuality *quality)
{
    for (const auto &m : kUpscalerModes) {
        if (m.aa == aa) {
            if (kind) *kind = m.kind;
            if (quality) *quality = m.quality;
            return 1;
        }
    }
    if (kind) *kind = AURORA_UPSCALER_NONE;
    if (quality) *quality = AURORA_UPSCALE_QUALITY;
    return 0;
}

/* Selects the AA mode's upscaler in Aurora (none for the other modes). It
 * takes effect at the next frame; MSAA/SSAA/FXAA must already be off. */
extern "C" void mp6_launcher_apply_upscaler(int aa)
{
    AuroraUpscaler kind;
    AuroraUpscaleQuality quality;
    mp6_aa_upscaler(aa, &kind, &quality);
    aurora_set_upscaler(kind, quality);
}

/* The six enhancement fields of g_cfg, as the seam's own value struct. The
 * config IS the source of truth in launcher mode; this is just the shape the
 * preset table, the derivation and the published store all speak. */
static Mp6EnhValues mp6_launcher_enh_values_of(const Mp6LauncherConfig &c)
{
    Mp6EnhValues v;
    v.widescreen = c.widescreen;
    v.unlockedFps = c.unlockedFps;
    v.shadowQuality = c.shadowQuality;
    v.aa = c.aa;
    v.sfxVoices = c.sfxVoices;
    v.heapScale = c.heapScale;
    v.ambientOcclusion = c.ambientOcclusion;
    v.bloom = c.bloom;
    v.cameraEffects = c.cameraEffects;
    return v;
}

static void mp6_launcher_enh_store(const Mp6EnhValues *v)
{
    g_cfg.widescreen = v->widescreen;
    g_cfg.unlockedFps = v->unlockedFps;
    g_cfg.shadowQuality = v->shadowQuality;
    g_cfg.aa = v->aa;
    g_cfg.sfxVoices = v->sfxVoices;
    g_cfg.heapScale = v->heapScale;
    g_cfg.ambientOcclusion = v->ambientOcclusion;
    g_cfg.bloom = v->bloom;
    g_cfg.cameraEffects = v->cameraEffects;
}

/* Publish the user's six settings to the seam every consumer reads. Called
 * after a config load and after every settings change. NEVER called in
 * automation mode -- that is what keeps mp6_enh_*() answering retail there,
 * exactly like the mp6_launcher_cfg_* accessors' own "automation never sees a
 * non-default value" contract (section 4). */
/* Texture filtering: the config in launcher mode, off in automation, and
 * MP6_ANISOTROPY / MP6_TEXTURE_UPSCALE over either (Aurora clamps both). */
extern "C" void mp6_launcher_apply_texture_filtering(void)
{
    int anisotropy = g_launcherMode ? g_cfg.anisotropy : 1;
    int upscale = g_launcherMode ? g_cfg.textureUpscale : 1;
    if (const char *env = getenv("MP6_ANISOTROPY")) anisotropy = atoi(env);
    if (const char *env = getenv("MP6_TEXTURE_UPSCALE")) upscale = atoi(env);
    aurora_set_texture_filtering((uint32_t)(anisotropy > 1 ? anisotropy : 1), (uint32_t)(upscale > 1 ? upscale : 1));
    /* Tight particle shapes stand down for textures that now get mips. */
    mp6_particle_hull_note_anisotropy((unsigned)(anisotropy > 1 ? anisotropy : 1));
}

static void mp6_launcher_publish_enh(void)
{
    if (!g_launcherMode) return;
    const Mp6EnhValues v = mp6_launcher_enh_values_of(g_cfg);
    mp6_enh_set_values(&v);
    mp6_rt_shadows_set_enabled(g_cfg.rtShadows);
    mp6_rt_gi_set_enabled(g_cfg.rtGi);
    mp6_rt_pbr_set_enabled(g_cfg.rtPbr);
    mp6_rt_ao_set_enabled(g_cfg.rtAo);
    /* Not an enhancement, but published on the same load/change path. */
    mp6_unlock_all_set_enabled(g_cfg.unlockAll);
    mp6_quick_play_set_speed(g_cfg.quickPlay);
    mp6_mic_set_enabled(g_cfg.microphone);
    mp6_launcher_apply_texture_filtering();
}

static void mp6_launcher_defaults(void)
{
    g_cfg.skipLauncher = 0;
    g_cfg.windowMode = MP6_WINMODE_WINDOWED;
    g_cfg.windowScale = 0.0f;
    g_cfg.vsync = 1;
    g_cfg.hdr = 0; /* opt-in; acts only where the window's display has HDR on */
    g_cfg.smoothFrames = 1; /* Smooth is the default Unlocked FPS mode (Rashed, 2026-10-22) */
    g_cfg.shadowSoft = 1;
    g_cfg.rtShadows = 0;
    g_cfg.rtGi = 0;
    g_cfg.rtPbr = 0;
    g_cfg.rtAo = 0;
    g_cfg.perPixelLighting = 0;
    g_cfg.anisotropy = 1;
    g_cfg.textureUpscale = 1;
    g_cfg.gpuBoost = 0;
    g_cfg.bloomChain = 0;
    snprintf(g_cfg.backend, sizeof(g_cfg.backend), "auto");
    /* "auto" = the highest-refresh attached output. See launcher_state.hpp's
     * field comment: this is the one default in this function that changes
     * existing behaviour on purpose. */
    snprintf(g_cfg.display, sizeof(g_cfg.display), "auto");
    g_cfg.windowX = -1;
    g_cfg.windowY = -1;
    g_cfg.showFps = 0;
    g_cfg.fpsCorner = 1; /* Upper right keeps the touch menu clear. */
    g_cfg.tickHz = 60.0;
    g_cfg.contentRoot[0] = '\0';
    g_cfg.masterVolume = 100;
    g_cfg.musicVolume = 100;
    g_cfg.sfxVolume = 100;
    g_cfg.menuMotion = 1;
    g_cfg.unlockAll = 0;
    g_cfg.quickPlay = MP6_QUICK_PLAY_OFF;
    g_cfg.microphone = 1;
    g_cfg.touch = mp6_touch_defaults();
    /* A fresh install starts on the Modern preset; every enhancement has an off
         * switch. Launcher-only: automation never publishes these. An existing
         * config keeps its settings (legacy video.* keys are still read); only
         * voices and heaps, which have no older key, take the Modern value. */
    Mp6EnhValues defaults;
    mp6_enh_defaults(&defaults);
    mp6_launcher_enh_store(&defaults);
    /* ...and the default tier's picture settings outside that block. */
    Mp6EnhPresetExtras extras;
    mp6_enh_preset_extras(MP6_ENH_PRESET_DEFAULT, &extras);
    g_cfg.perPixelLighting = extras.perPixelLighting;
    g_cfg.anisotropy = extras.anisotropy;
    g_cfg.textureUpscale = extras.textureUpscale;
}

/* =======================================================================
 * 2. Flat JSON read/write. Unknown keys are ignored, but syntax is strict
 * and the parse is transactional: malformed input applies no prefix of
 * settings and leaves the caller's defaults intact.
 * ======================================================================= */

enum Mp6ConfigKeyBit : uint64_t {
    MP6_CFG_UNLOCK_ALL = 1ull << 32, /* 64-bit mask: bits 0..31 are all taken */
    /* 33 is reserved for fps-retained-replay's smooth-frames key. */
    MP6_CFG_QUICK_PLAY = 1ull << 34,
    MP6_CFG_MICROPHONE = 1ull << 35,
    MP6_CFG_ENH_BLOOM = 1ull << 36,
    MP6_CFG_ENH_CAMERA_EFFECTS = 1ull << 37,
    MP6_CFG_HDR = 1ull << 38,
    MP6_CFG_MENU_MOTION = 1u << 31,
    MP6_CFG_SKIP = 1u << 0,
    MP6_CFG_WINDOW_MODE = 1u << 1,
    MP6_CFG_WINDOW_SCALE = 1u << 2,
    MP6_CFG_VSYNC = 1u << 3,
    MP6_CFG_BACKEND = 1u << 4,
    MP6_CFG_SHOW_FPS = 1u << 5,
    MP6_CFG_FPS_CORNER = 1u << 6,
    MP6_CFG_TICK_HZ = 1u << 7,
    MP6_CFG_CONTENT_ROOT = 1u << 8,
    MP6_CFG_MASTER_VOLUME = 1u << 9,
    MP6_CFG_WIDESCREEN = 1u << 10,
    MP6_CFG_SHADOW_QUALITY = 1u << 11,
    MP6_CFG_UNLOCKED_FPS = 1u << 12,
    MP6_CFG_AA = 1u << 13,
    MP6_CFG_OLD_MSAA = 1u << 14,
    /* The `enhancements` block. The config file is FLAT by construction (this
     * file's section-2 header comment) -- a dotted prefix IS how this model
     * spells a block, exactly like `video.` and `game.` already do, and it
     * keeps the strict, transactional, duplicate-rejecting parser below
     * unchanged. Where a key here overlaps a legacy `video.` one, the
     * enhancements key WINS regardless of the order they appear in the file
     * (resolved after the loop, not during it). */
    MP6_CFG_ENH_PRESET = 1u << 15,
    MP6_CFG_ENH_WIDESCREEN = 1u << 16,
    MP6_CFG_ENH_UNLOCKED_FPS = 1u << 17,
    MP6_CFG_ENH_SHADOW_QUALITY = 1u << 18,
    MP6_CFG_ENH_AA = 1u << 19,
    MP6_CFG_ENH_SFX_VOICES = 1u << 20,
    MP6_CFG_ENH_HEAP_SCALE = 1u << 21,
    /* Launch-output selection. Three keys rather than one because they answer
     * different questions with different lifetimes: video.display is a
     * PREFERENCE ("which output"), video.window_x/_y are a REMEMBERED FACT
     * ("where it was last"), and the remembered fact wins when it is still
     * valid. Folding them into one string key would have made "remember where
     * I put it" and "always open on the fastest panel" mutually exclusive. */
    MP6_CFG_DISPLAY = 1u << 22,
    MP6_CFG_WINDOW_X = 1u << 23,
    MP6_CFG_WINDOW_Y = 1u << 24,
    MP6_CFG_TOUCH_ENABLED = 1u << 25,
    MP6_CFG_TOUCH_SIZE = 1u << 26,
    MP6_CFG_TOUCH_OPACITY = 1u << 27,
    MP6_CFG_TOUCH_FLOATING = 1u << 28,
    MP6_CFG_TOUCH_LAYOUT = 1u << 29,
    MP6_CFG_ENH_AMBIENT_OCCLUSION = 1u << 30,
    MP6_CFG_SMOOTH_FRAMES = 1ull << 33,
    MP6_CFG_SHADOW_SOFT = 1ull << 40,
    MP6_CFG_PER_PIXEL_LIGHTING = 1ull << 41,
    MP6_CFG_ANISOTROPY = 1ull << 42,
    MP6_CFG_TEXTURE_UPSCALE = 1ull << 43,
    MP6_CFG_MUSIC_VOLUME = 1ull << 44,
    MP6_CFG_SFX_VOLUME = 1ull << 45,
    MP6_CFG_RT_SHADOWS = 1ull << 46,
    MP6_CFG_RT_AO = 1ull << 47,
    MP6_CFG_GPU_BOOST = 1ull << 48,
    MP6_CFG_BLOOM_CHAIN = 1ull << 49,
    MP6_CFG_RT_GI = 1ull << 50,
    MP6_CFG_RT_PBR = 1ull << 51,
};

static uint64_t js_known_key_bit(const char *key)
{
    if (strcmp(key, "game.unlock_all") == 0) return MP6_CFG_UNLOCK_ALL;
    if (strcmp(key, "game.quick_play") == 0) return MP6_CFG_QUICK_PLAY;
    if (strcmp(key, "game.microphone") == 0) return MP6_CFG_MICROPHONE;
    if (strcmp(key, "interface.menu_motion") == 0) return MP6_CFG_MENU_MOTION;
    if (strcmp(key, "enhancements.ambient_occlusion") == 0) return MP6_CFG_ENH_AMBIENT_OCCLUSION;
    if (strcmp(key, "enhancements.bloom") == 0) return MP6_CFG_ENH_BLOOM;
    if (strcmp(key, "enhancements.camera_effects") == 0) return MP6_CFG_ENH_CAMERA_EFFECTS;
    if (strcmp(key, "video.hdr") == 0) return MP6_CFG_HDR;
    if (strcmp(key, "touch.enabled") == 0) return MP6_CFG_TOUCH_ENABLED;
    if (strcmp(key, "touch.size") == 0) return MP6_CFG_TOUCH_SIZE;
    if (strcmp(key, "touch.opacity") == 0) return MP6_CFG_TOUCH_OPACITY;
    if (strcmp(key, "touch.floating") == 0) return MP6_CFG_TOUCH_FLOATING;
    if (strcmp(key, "touch.layout") == 0) return MP6_CFG_TOUCH_LAYOUT;
    if (strcmp(key, "launcher.skip") == 0) return MP6_CFG_SKIP;
    if (strcmp(key, "video.window_mode") == 0) return MP6_CFG_WINDOW_MODE;
    if (strcmp(key, "video.window_scale") == 0) return MP6_CFG_WINDOW_SCALE;
    if (strcmp(key, "video.vsync") == 0) return MP6_CFG_VSYNC;
    /* video.frame_blending replaced video.smooth_frames when Smooth became the
     * default: an old config's smooth_frames=false was written by every save
     * while Responsive was the default, not chosen, so it is not carried over
     * (the old key falls through to the tolerant unknown-key ignore). */
    if (strcmp(key, "video.frame_blending") == 0) return MP6_CFG_SMOOTH_FRAMES;
    if (strcmp(key, "video.shadow_soft") == 0) return MP6_CFG_SHADOW_SOFT;
    if (strcmp(key, "video.rt_shadows") == 0) return MP6_CFG_RT_SHADOWS;
    if (strcmp(key, "video.rt_gi") == 0) return MP6_CFG_RT_GI;
    if (strcmp(key, "video.rt_pbr") == 0) return MP6_CFG_RT_PBR;
    if (strcmp(key, "video.rt_ao") == 0) return MP6_CFG_RT_AO;
    if (strcmp(key, "video.per_pixel_lighting") == 0) return MP6_CFG_PER_PIXEL_LIGHTING;
    if (strcmp(key, "video.anisotropy") == 0) return MP6_CFG_ANISOTROPY;
    if (strcmp(key, "video.texture_upscale") == 0) return MP6_CFG_TEXTURE_UPSCALE;
    if (strcmp(key, "video.backend") == 0) return MP6_CFG_BACKEND;
    if (strcmp(key, "video.display") == 0) return MP6_CFG_DISPLAY;
    if (strcmp(key, "video.window_x") == 0) return MP6_CFG_WINDOW_X;
    if (strcmp(key, "video.window_y") == 0) return MP6_CFG_WINDOW_Y;
    if (strcmp(key, "video.show_fps") == 0) return MP6_CFG_SHOW_FPS;
    if (strcmp(key, "video.fps_corner") == 0) return MP6_CFG_FPS_CORNER;
    if (strcmp(key, "game.tick_hz") == 0) return MP6_CFG_TICK_HZ;
    if (strcmp(key, "game.content_root") == 0) return MP6_CFG_CONTENT_ROOT;
    if (strcmp(key, "audio.master_volume") == 0) return MP6_CFG_MASTER_VOLUME;
    if (strcmp(key, "audio.music_volume") == 0) return MP6_CFG_MUSIC_VOLUME;
    if (strcmp(key, "audio.sfx_volume") == 0) return MP6_CFG_SFX_VOLUME;
    if (strcmp(key, "video.widescreen") == 0) return MP6_CFG_WIDESCREEN;
    if (strcmp(key, "video.shadow_quality") == 0) return MP6_CFG_SHADOW_QUALITY;
    if (strcmp(key, "video.unlocked_fps") == 0) return MP6_CFG_UNLOCKED_FPS;
    if (strcmp(key, "video.aa") == 0) return MP6_CFG_AA;
    if (strcmp(key, "video.msaa") == 0) return MP6_CFG_OLD_MSAA;
    if (strcmp(key, "enhancements.preset") == 0) return MP6_CFG_ENH_PRESET;
    if (strcmp(key, "enhancements.widescreen") == 0) return MP6_CFG_ENH_WIDESCREEN;
    if (strcmp(key, "enhancements.unlocked_fps") == 0) return MP6_CFG_ENH_UNLOCKED_FPS;
    if (strcmp(key, "enhancements.shadow_quality") == 0) return MP6_CFG_ENH_SHADOW_QUALITY;
    if (strcmp(key, "enhancements.aa") == 0) return MP6_CFG_ENH_AA;
    if (strcmp(key, "enhancements.sfx_voices") == 0) return MP6_CFG_ENH_SFX_VOICES;
    if (strcmp(key, "enhancements.heap_scale") == 0) return MP6_CFG_ENH_HEAP_SCALE;
    return 0;
}

static bool js_known_string_key(uint64_t bit)
{
    return bit == MP6_CFG_WINDOW_MODE || bit == MP6_CFG_BACKEND ||
           bit == MP6_CFG_CONTENT_ROOT || bit == MP6_CFG_ENH_PRESET ||
            bit == MP6_CFG_DISPLAY || bit == MP6_CFG_TOUCH_LAYOUT;
}

static bool js_backend_valid(const char *value)
{
    return strcmp(value, "auto") == 0 || strcmp(value, "d3d12") == 0 ||
           strcmp(value, "d3d11") == 0 || strcmp(value, "vulkan") == 0 ||
           strcmp(value, "metal") == 0 || strcmp(value, "opengl") == 0 ||
           strcmp(value, "opengles") == 0 || strcmp(value, "webgpu") == 0;
}

/* A JSON number destined for one of the six enhancement ladders. Anything that
 * is not a small whole number cannot be ON a ladder, so it becomes -1 and
 * mp6_enh_values_sanitize() degrades it to that field's retail value -- which
 * also keeps a huge or non-finite double from ever being cast to int (that
 * cast is undefined behavior, not a large int). */
static int js_enh_int(double v)
{
    if (!(v >= -1024.0 && v <= 1024.0) || v != std::floor(v)) return -1;
    return (int)v;
}

static int mp6_launcher_parse_config(const char *text)
{
    enum ValueKind { VALUE_OTHER, VALUE_STRING, VALUE_BOOL, VALUE_NUMBER };
    Mp6LauncherConfig parsed = g_cfg;
    char key[64];
    char sval[1024];
    const char *p = mp6_json_skip_ws(text);
    uint64_t seen = 0;
    bool first = true;
    /* Precedence, independent of key order in the file:
         *   enhancements.<key> > enhancements.preset > video.<key> > default
         * (Declared before the first goto, which can't jump over an initializer.) */
    Mp6EnhValues enh = {};
    int enhPreset = MP6_ENH_PRESET_CUSTOM;
    char enhPresetName[32] = "";

    if (p == nullptr || *p != '{') goto malformed;
    p = mp6_json_skip_ws(p + 1);

    while (*p != '}') {
        uint64_t bit;
        uint64_t seenBefore;
        ValueKind kind = VALUE_OTHER;
        bool boolValue = false;
        double numberValue = 0.0;
        const char *valueEnd = nullptr;

        if (*p == '\0') goto malformed;
        if (!first) {
            if (*p != ',') goto malformed;
            p = mp6_json_skip_ws(p + 1);
            if (*p == '}') goto malformed; /* no trailing comma */
        }
        first = false;
        p = mp6_json_parse_string(p, key, sizeof(key));
        if (p == nullptr) goto malformed;
        bit = js_known_key_bit(key);
        seenBefore = seen;
        if (bit != 0 && (seen & bit) != 0) goto malformed; /* ambiguous duplicate */
        seen |= bit;
        p = mp6_json_skip_ws(p);
        if (*p != ':') goto malformed;
        p = mp6_json_skip_ws(p + 1);

        if (*p == '"') { /* string value */
            valueEnd = mp6_json_parse_string(p,
                                              js_known_string_key(bit) ? sval : nullptr,
                                              js_known_string_key(bit) ? sizeof(sval) : 0);
            if (valueEnd == nullptr) goto malformed;
            kind = VALUE_STRING;
        } else if (strncmp(p, "true", 4) == 0) {
            valueEnd = p + 4;
            boolValue = true;
            kind = VALUE_BOOL;
        } else if (strncmp(p, "false", 5) == 0) {
            valueEnd = p + 5;
            boolValue = false;
            kind = VALUE_BOOL;
        } else if (*p == '-' || (*p >= '0' && *p <= '9')) {
            valueEnd = mp6_json_parse_number(p, &numberValue);
            if (valueEnd == nullptr) goto malformed;
            kind = VALUE_NUMBER;
        } else {
            valueEnd = mp6_json_skip_value(p); /* strict object/array/null for unknown/future keys */
            if (valueEnd == nullptr) goto malformed;
        }

        if (kind == VALUE_STRING) {
            if (bit == MP6_CFG_TOUCH_LAYOUT) {
                mp6_touch_layout_read(sval, parsed.touch);
            } else if (bit == MP6_CFG_WINDOW_MODE) {
                parsed.windowMode = strcmp(sval, "fullscreen") == 0
                                        ? MP6_WINMODE_FULLSCREEN : MP6_WINMODE_WINDOWED;
            } else if (bit == MP6_CFG_BACKEND) {
                snprintf(parsed.backend, sizeof(parsed.backend), "%s",
                         js_backend_valid(sval) ? sval : "auto");
            } else if (bit == MP6_CFG_DISPLAY) {
                /* No validity check: valid names are whatever is plugged in, which isn't
                                 * known until launch; an unmatched name falls back to auto there. Only
                                 * "" is normalized, since it would match any display. */
                snprintf(parsed.display, sizeof(parsed.display), "%s",
                         (sval[0] != '\0') ? sval : "auto");
            } else if (bit == MP6_CFG_CONTENT_ROOT) {
                if (mp6_path_copy_checked(parsed.contentRoot,
                                          sizeof(parsed.contentRoot), sval) != 0) {
                    printf("[LAUNCHER] config.json: game.content_root is too long -- keeping auto resolution\n");
                    parsed.contentRoot[0] = '\0';
                }
            } else if (bit == MP6_CFG_ENH_PRESET) {
                /* The stored preset NAME. Never authoritative over the six
                 * values -- it is a base for whichever of them a hand-edited
                 * file leaves out, and the label the UI shows is always
                 * re-derived from the values (mp6_enh_preset_derive). A name
                 * that matches no tier resolves to Custom and changes
                 * nothing. */
                snprintf(enhPresetName, sizeof(enhPresetName), "%s", sval);
            }
        } else if (kind == VALUE_BOOL) {
            /* "video.aspect_locked" is deliberately NOT read anymore (the
             * "Lock 4:3" row was removed -- Widescreen is the one aspect
             * switch); an old config's key falls through to the tolerant
             * unknown-key ignore below, and the built-in default (locked
             * whenever Widescreen is off) applies. */
            if      (bit == MP6_CFG_SKIP)          parsed.skipLauncher = boolValue;
            else if (bit == MP6_CFG_MENU_MOTION)   parsed.menuMotion = boolValue;
            else if (bit == MP6_CFG_UNLOCK_ALL)    parsed.unlockAll = boolValue;
            else if (bit == MP6_CFG_MICROPHONE)    parsed.microphone = boolValue;
            else if (bit == MP6_CFG_VSYNC)         parsed.vsync = boolValue;
            else if (bit == MP6_CFG_HDR)           parsed.hdr = boolValue;
            else if (bit == MP6_CFG_SMOOTH_FRAMES) parsed.smoothFrames = boolValue;
            else if (bit == MP6_CFG_SHADOW_SOFT) parsed.shadowSoft = boolValue;
            else if (bit == MP6_CFG_RT_SHADOWS) parsed.rtShadows = boolValue;
            else if (bit == MP6_CFG_RT_GI) parsed.rtGi = boolValue;
            else if (bit == MP6_CFG_RT_PBR) parsed.rtPbr = boolValue;
            else if (bit == MP6_CFG_RT_AO) parsed.rtAo = boolValue;
            else if (bit == MP6_CFG_PER_PIXEL_LIGHTING) parsed.perPixelLighting = boolValue;
            else if (bit == MP6_CFG_SHOW_FPS)      parsed.showFps = boolValue;
            else if (bit == MP6_CFG_WIDESCREEN)    parsed.widescreen = boolValue;
            else if (bit == MP6_CFG_UNLOCKED_FPS)  parsed.unlockedFps = boolValue;
            else if (bit == MP6_CFG_TOUCH_ENABLED) parsed.touch.enabled = boolValue;
            else if (bit == MP6_CFG_TOUCH_FLOATING) parsed.touch.floating = boolValue;
            else if (bit == MP6_CFG_ENH_WIDESCREEN)   enh.widescreen = boolValue;
            else if (bit == MP6_CFG_ENH_UNLOCKED_FPS) enh.unlockedFps = boolValue;
        } else if (kind == VALUE_NUMBER) {
            const double v = numberValue;
            if (bit == MP6_CFG_TOUCH_SIZE) {
                parsed.touch.size = (v >= 75 && v <= 150 && v == std::floor(v)) ? (int)v : 100;
            } else if (bit == MP6_CFG_TOUCH_OPACITY) {
                parsed.touch.opacity = (v >= 20 && v <= 100 && v == std::floor(v)) ? (int)v : 55;
            } else if (bit == MP6_CFG_WINDOW_SCALE) {
                parsed.windowScale = (v >= 0.0 && v <= 16.0) ? (float)v : 0.0f;
            }
            else if (bit == MP6_CFG_FPS_CORNER) {
                parsed.fpsCorner = (v >= 0.0 && v <= 3.0 && v == std::floor(v)) ? (int)v : 0;
            }
            else if (bit == MP6_CFG_ANISOTROPY) {
                parsed.anisotropy = (v == 2.0 || v == 4.0 || v == 8.0 || v == 16.0) ? (int)v : 1;
            }
            else if (bit == MP6_CFG_TEXTURE_UPSCALE) {
                parsed.textureUpscale = (v >= 2.0 && v <= 4.0 && v == std::floor(v)) ? (int)v : 1;
            }
            else if (bit == MP6_CFG_QUICK_PLAY) {
                parsed.quickPlay = (v >= MP6_QUICK_PLAY_OFF && v <= MP6_QUICK_PLAY_MAX && v == std::floor(v))
                                       ? (int)v : MP6_QUICK_PLAY_OFF;
            }
            else if (bit == MP6_CFG_TICK_HZ) {
                parsed.tickHz = (v == 0.0 || (v >= 1.0 && v <= 1000.0)) ? v : 60.0;
            }
            else if (bit == MP6_CFG_WINDOW_X || bit == MP6_CFG_WINDOW_Y) {
                /* Desktop coordinates may be negative (outputs left of the primary). -1 is
                                 * unset; out-of-range or non-integral values become unset, not
                                 * clamped. Positions off every output are refused at launch. */
                const int coord = (v >= -32768.0 && v <= 32767.0 && v == std::floor(v))
                                      ? (int)v : -1;
                if (bit == MP6_CFG_WINDOW_X) parsed.windowX = coord;
                else                         parsed.windowY = coord;
            }
            else if (bit == MP6_CFG_MASTER_VOLUME || bit == MP6_CFG_MUSIC_VOLUME ||
                     bit == MP6_CFG_SFX_VOLUME) {
                const int volume = (v >= 0.0 && v <= 100.0 && v == std::floor(v)) ? (int)v : 100;
                if (bit == MP6_CFG_MASTER_VOLUME) parsed.masterVolume = volume;
                else if (bit == MP6_CFG_MUSIC_VOLUME) parsed.musicVolume = volume;
                else parsed.sfxVolume = volume;
            }
            else if (bit == MP6_CFG_SHADOW_QUALITY) {
                /* Tolerant by construction (this file's own header
                 * comment): anything outside the five valid scales --
                 * missing key, a future downgrade, or hand-edited JSON --
                 * falls back to 1 (native), never a crash or an
                 * out-of-range shadowP->size downstream. */
                parsed.shadowQuality = (v == 1.0 || v == 2.0 || v == 4.0 ||
                                        v == 8.0 || v == 16.0) ? (int)v : 1;
            }
            /* "video.fi_mode" is deliberately NOT read anymore (the "FPS
             * Smoothing Mode" row was removed -- model-level interpolation is
             * the one and only mechanism Unlocked FPS uses). An old config's
             * key falls through to the tolerant unknown-key ignore at the end
             * of this chain, exactly like the retired "video.aspect_locked"
             * above: the value is consumed by strtod and discarded, no error,
             * no parse stop. */
            else if (bit == MP6_CFG_AA) {
                /* Anti-Aliasing (Mp6AaMode): tolerant by construction, same
                 * shape as shadow_quality just above -- anything outside the
                 * known modes (missing key, a future value, hand-edited JSON)
                 * falls back to OFF, never a bogus mechanism downstream. */
                if (v >= (double)MP6_AA_OFF && v <= (double)MP6_AA_UPSCALER_LAST && v == (double)(int)v) {
                    parsed.aa = (int)v;
                } else {
                    parsed.aa = MP6_AA_OFF;
                }
            }
            else if (bit == MP6_CFG_OLD_MSAA) {
                /* Backward-compat migration: P1 shipped a standalone
                 * video.msaa key; an existing pre-unification config carries
                 * msaa=4 and no video.aa. Map that onto the unified enum.
                 * Upgrade-only (never clobbers a video.aa the same file might
                 * also carry); new configs write video.aa exclusively. */
                if ((seenBefore & MP6_CFG_AA) == 0 && v == 4.0) {
                    parsed.aa = MP6_AA_MSAA4X;
                }
            }
            /* The `enhancements` block's numeric members. No per-key range
             * check here on purpose: mp6_enh_values_sanitize() below is the
             * ONE ladder for all six (and for the environment levers, and for
             * whatever the UI writes), so an off-ladder value degrades to
             * retail in exactly one place instead of four. */
            else if (bit == MP6_CFG_ENH_SHADOW_QUALITY) enh.shadowQuality = js_enh_int(v);
            else if (bit == MP6_CFG_ENH_AA)             enh.aa = js_enh_int(v);
            else if (bit == MP6_CFG_ENH_AMBIENT_OCCLUSION) enh.ambientOcclusion = js_enh_int(v);
            else if (bit == MP6_CFG_ENH_BLOOM)          enh.bloom = js_enh_int(v);
            else if (bit == MP6_CFG_ENH_CAMERA_EFFECTS) enh.cameraEffects = js_enh_int(v);
            else if (bit == MP6_CFG_ENH_SFX_VOICES)     enh.sfxVoices = js_enh_int(v);
            else if (bit == MP6_CFG_ENH_HEAP_SCALE)     enh.heapScale = js_enh_int(v);
        }
        p = mp6_json_skip_ws(valueEnd);
        if (*p != ',' && *p != '}') goto malformed;
    }
    p = mp6_json_skip_ws(p + 1);
    if (*p != '\0') goto malformed;

    /* Resolve the enhancements block over the legacy video.* keys: old configs
         * keep their meaning, and the block wins when present. */
    {
        Mp6EnhValues resolved = mp6_launcher_enh_values_of(parsed);
        if ((seen & MP6_CFG_ENH_PRESET) != 0) {
            enhPreset = mp6_enh_preset_from_name(enhPresetName);
            if (enhPreset != MP6_ENH_PRESET_CUSTOM) {
                /* A named tier is the base for every enhancement key the file
                 * leaves out -- the affordance that makes
                 * `"enhancements.preset": "vanilla"` alone a working
                 * hand-edit. Individual keys below still win over it. */
                mp6_enh_preset_values(enhPreset, &resolved);
            }
        }
        if ((seen & MP6_CFG_ENH_WIDESCREEN) != 0)     resolved.widescreen = enh.widescreen;
        if ((seen & MP6_CFG_ENH_UNLOCKED_FPS) != 0)   resolved.unlockedFps = enh.unlockedFps;
        if ((seen & MP6_CFG_ENH_SHADOW_QUALITY) != 0) resolved.shadowQuality = enh.shadowQuality;
        if ((seen & MP6_CFG_ENH_AA) != 0)             resolved.aa = enh.aa;
        if ((seen & MP6_CFG_ENH_SFX_VOICES) != 0)     resolved.sfxVoices = enh.sfxVoices;
        if ((seen & MP6_CFG_ENH_HEAP_SCALE) != 0)     resolved.heapScale = enh.heapScale;
        if ((seen & MP6_CFG_ENH_AMBIENT_OCCLUSION) != 0) resolved.ambientOcclusion = enh.ambientOcclusion;
        if ((seen & MP6_CFG_ENH_BLOOM) != 0)          resolved.bloom = enh.bloom;
        if ((seen & MP6_CFG_ENH_CAMERA_EFFECTS) != 0) resolved.cameraEffects = enh.cameraEffects;
        mp6_enh_values_sanitize(&resolved);
        /* Migrate only scales absent from this platform's menu. Mobile
         * Modern+ uses 8x, even after another edit makes it Custom. */
        if (resolved.shadowQuality == 2 || (!MP6_ENH_MOBILE_PRESETS && resolved.shadowQuality == 8)) {
            resolved.shadowQuality = 4;
        }
        parsed.widescreen = resolved.widescreen;
        parsed.unlockedFps = resolved.unlockedFps;
        parsed.shadowQuality = resolved.shadowQuality;
        parsed.aa = resolved.aa;
        parsed.sfxVoices = resolved.sfxVoices;
        parsed.heapScale = resolved.heapScale;
        parsed.ambientOcclusion = resolved.ambientOcclusion;
        parsed.bloom = resolved.bloom;
        parsed.cameraEffects = resolved.cameraEffects;
    }

    g_cfg = parsed;
    return 1;

malformed:
    printf("[LAUNCHER] config.json is malformed, ambiguous, or out of range -- using defaults\n");
    return 0;
}

static void mp6_launcher_config_save(void)
{
    char rootEsc[sizeof(g_cfg.contentRoot) * 6u + 1u];
    /* video.display holds an SDL_GetDisplayName string, which is vendor EDID
     * text this code does not control -- it must be JSON-escaped for the same
     * reason game.content_root is. An unencodable name degrades to "auto"
     * rather than writing a broken file: the whole config is read
     * transactionally, so one bad string would discard every other setting on
     * the next launch. */
    char displayEsc[sizeof(g_cfg.display) * 6u + 1u];
    char temporary[sizeof(g_configPath) + 32u];
    FILE *f = nullptr;
    unsigned int attempt;
    int failed;
    if (g_configPath[0] == '\0') return;
    if (!mp6_json_escape_string(g_cfg.contentRoot, rootEsc, sizeof(rootEsc))) {
        printf("[LAUNCHER] content path is too large to encode in config.json\n");
        return;
    }
    if (!mp6_json_escape_string(g_cfg.display, displayEsc, sizeof(displayEsc))) {
        printf("[LAUNCHER] display name is too large to encode in config.json -- "
               "saving video.display as \"auto\"\n");
        snprintf(displayEsc, sizeof(displayEsc), "auto");
    }
    for (attempt = 0; attempt < 32u; ++attempt) {
        int written = snprintf(temporary, sizeof(temporary), "%s.tmp.%02u",
                               g_configPath, attempt);
        if (written < 0 || (size_t)written >= sizeof(temporary)) break;
        f = mp6_fopen_utf8(temporary, "wbx");
        if (f != nullptr) break;
    }
    if (f == NULL) {
        printf("[LAUNCHER] could not create a temporary config for %s\n", g_configPath);
        return;
    }
    /* video.aspect_locked is no longer written (ignored on read). The four legacy
         * video.* enhancement keys are still written, mirroring the block, so older
         * builds read the file correctly. enhancements.preset is only a label
         * derived from the saved picture preferences. */
    {
    const Mp6EnhValues enh = mp6_launcher_enh_values_of(g_cfg);
    char touchLayout[256];
    mp6_touch_layout_write(g_cfg.touch, touchLayout);
    failed = fprintf(f,
            "{\n"
            "    \"launcher.skip\": %s,\n"
            "    \"video.window_mode\": \"%s\",\n"
            "    \"video.window_scale\": %g,\n"
            "    \"video.vsync\": %s,\n"
            "    \"video.hdr\": %s,\n"
            "    \"video.frame_blending\": %s,\n"
            "    \"video.shadow_soft\": %s,\n"
            "    \"video.rt_shadows\": %s,\n"
            "    \"video.rt_gi\": %s,\n"
            "    \"video.rt_pbr\": %s,\n"
            "    \"video.rt_ao\": %s,\n"
            "    \"video.per_pixel_lighting\": %s,\n"
            "    \"video.anisotropy\": %d,\n"
            "    \"video.texture_upscale\": %d,\n"
            "    \"video.backend\": \"%s\",\n"
            "    \"video.display\": \"%s\",\n"
            "    \"video.window_x\": %d,\n"
            "    \"video.window_y\": %d,\n"
            "    \"video.show_fps\": %s,\n"
            "    \"video.fps_corner\": %d,\n"
            "    \"game.tick_hz\": %g,\n"
            "    \"game.content_root\": \"%s\",\n"
            "    \"game.unlock_all\": %s,\n"
            "    \"game.quick_play\": %d,\n"
            "    \"game.microphone\": %s,\n"
            "    \"audio.master_volume\": %d,\n"
            "    \"audio.music_volume\": %d,\n"
            "    \"audio.sfx_volume\": %d,\n"
            "    \"interface.menu_motion\": %s,\n"
            "    \"video.widescreen\": %s,\n"
            "    \"video.shadow_quality\": %d,\n"
            "    \"video.unlocked_fps\": %s,\n"
            "    \"video.aa\": %d,\n"
            "    \"enhancements.preset\": \"%s\",\n"
            "    \"enhancements.widescreen\": %s,\n"
            "    \"enhancements.unlocked_fps\": %s,\n"
            "    \"enhancements.shadow_quality\": %d,\n"
            "    \"enhancements.aa\": %d,\n"
            "    \"enhancements.sfx_voices\": %d,\n"
            "    \"enhancements.heap_scale\": %d,\n"
            "    \"enhancements.ambient_occlusion\": %d,\n"
            "    \"enhancements.bloom\": %d,\n"
            "    \"enhancements.camera_effects\": %d,\n"
            "    \"touch.enabled\": %s,\n"
            "    \"touch.size\": %d,\n"
            "    \"touch.opacity\": %d,\n"
            "    \"touch.floating\": %s,\n"
            "    \"touch.layout\": \"%s\"\n"
            "}\n",
            g_cfg.skipLauncher ? "true" : "false",
            g_cfg.windowMode == MP6_WINMODE_FULLSCREEN ? "fullscreen" : "windowed",
            (double)g_cfg.windowScale,
            g_cfg.vsync ? "true" : "false",
            g_cfg.hdr ? "true" : "false",
            g_cfg.smoothFrames ? "true" : "false",
            g_cfg.shadowSoft ? "true" : "false",
            g_cfg.rtShadows ? "true" : "false",
            g_cfg.rtGi ? "true" : "false",
            g_cfg.rtPbr ? "true" : "false",
            g_cfg.rtAo ? "true" : "false",
            g_cfg.perPixelLighting ? "true" : "false",
            g_cfg.anisotropy,
            g_cfg.textureUpscale,
            g_cfg.backend,
            displayEsc,
            g_cfg.windowX,
            g_cfg.windowY,
            g_cfg.showFps ? "true" : "false",
            g_cfg.fpsCorner,
            g_cfg.tickHz,
            rootEsc,
            g_cfg.unlockAll ? "true" : "false",
            g_cfg.quickPlay,
            g_cfg.microphone ? "true" : "false",
            g_cfg.masterVolume,
            g_cfg.musicVolume,
            g_cfg.sfxVolume,
            g_cfg.menuMotion ? "true" : "false",
            g_cfg.widescreen ? "true" : "false", /* legacy mirror */
            g_cfg.shadowQuality, /* legacy mirror */
            g_cfg.unlockedFps ? "true" : "false", /* legacy mirror */
            g_cfg.aa, /* legacy mirror */
            mp6_enh_preset_name(mp6::ui::enh_preset_current()),
            enh.widescreen ? "true" : "false",
            enh.unlockedFps ? "true" : "false",
            enh.shadowQuality,
            enh.aa,
            enh.sfxVoices,
            enh.heapScale,
            enh.ambientOcclusion,
            enh.bloom,
            enh.cameraEffects,
            g_cfg.touch.enabled ? "true" : "false", g_cfg.touch.size,
            g_cfg.touch.opacity, g_cfg.touch.floating ? "true" : "false", touchLayout) < 0;
    }
    if (fflush(f) != 0 || ferror(f)) failed = 1;
    if (fclose(f) != 0) failed = 1;
    if (failed || mp6_replace_utf8(temporary, g_configPath) != 0) {
        (void)mp6_remove_utf8(temporary);
        printf("[LAUNCHER] config save failed; previous config is unchanged\n");
    }
}

/* =======================================================================
 * 3. Config location: next to the exe.
 * ======================================================================= */

static void mp6_launcher_resolve_paths(void)
{
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) /* config/saves under MP6_HOST_BASE */
    /* SDL_GetBasePath() is "./" on Android
     * (the app has no exe directory and cwd is "/", unwritable) -- the
     * config lives under the same base dir mp6_android_main publishes for
     * disc/save data (external files dir preferred), which is exported as
     * MP6_HOST_BASE BEFORE aurora_main runs. */
    const char *hostBase = getenv("MP6_HOST_BASE");
    if (hostBase != NULL && hostBase[0] != '\0') {
        if (mp6_path_join_checked(g_configPath, sizeof(g_configPath), hostBase,
                                  "mp6_config.json") != 0) {
            printf("[LAUNCHER] MP6_HOST_BASE is too long for config path -- config disabled\n");
        }
    } else {
        g_configPath[0] = '\0'; /* no writable base: defaults only, no save */
    }
#else
    const char *base = SDL_GetBasePath();
    if (base != NULL && base[0] != '\0') {
        if (mp6_path_join_checked(g_configPath, sizeof(g_configPath), base,
                                  "mp6_config.json") != 0) {
            printf("[LAUNCHER] executable path is too long for config path -- config disabled\n");
        }
    } else {
        mp6_path_copy_checked(g_configPath, sizeof(g_configPath), "mp6_config.json"); /* cwd fallback */
    }
#endif

    {
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) /* config/saves under MP6_HOST_BASE */
        /* Android's host seam already returns the complete absolute
         * <MP6_HOST_BASE>/saves target. Never prefix the base a second time. */
        if (mp6_host_save_dir(g_saveDirAbs, sizeof(g_saveDirAbs)) != 0) {
            g_saveDirAbs[0] = '\0';
        }
#else
        char rel[64];
        if (mp6_host_save_dir(rel, sizeof(rel)) != 0) {
            mp6_path_copy_checked(rel, sizeof(rel), "saves");
        }
#if defined(_WIN32)
        if (mp6_fullpath_utf8(g_saveDirAbs, sizeof(g_saveDirAbs), rel) != 0) {
            mp6_path_copy_checked(g_saveDirAbs, sizeof(g_saveDirAbs), rel);
        }
#else
        mp6_path_copy_checked(g_saveDirAbs, sizeof(g_saveDirAbs), rel);
#endif
#endif
    }
}

/* =======================================================================
 * 4. C API: mode decision + config accessors (the automation-compatibility
 * contract lives here).
 * ======================================================================= */

static void mp6_launcher_capture_initials(void);
static void mp6_launcher_predecode_art(void);

/* Soft shadow edges as last published: they cap the shadow maps' scale
 * (mp6_shadow_quality_scale), so turning them on or off re-sizes the maps. */
extern "C" int mp6_shadow_soft_edges(void);
static int g_shadowSoftSeen = -1;

extern "C" int mp6_launcher_decide_mode(int hasNumericArg, int hasInputScript, int *outShowMenu)
{
    /* Automation table (docs/TESTING.md):
         *
         *   MP6_LAUNCHER=0                        -> automation mode (no config, no menu)
         *   MP6_LAUNCHER=1                        -> launcher mode + menu, always
         *   MP6_LAUNCHER=2                        -> launcher mode, no menu at start: a scripted
         *                                            run under the player's own settings file
         *   (unset) numeric tick-budget argv      -> automation mode
         *   (unset) --input-script present        -> automation mode
         *   (unset) MP6_AUTO_START_TICKS nonempty -> automation mode
         *   (unset) plain interactive launch      -> launcher mode; menu unless launcher.skip
         *
         * Automation never reads the config and prints no [LAUNCHER] lines. */
    const char *ovr = getenv("MP6_LAUNCHER");
    (void)hasNumericArg;
    (void)hasInputScript;
    const int automation = 0;
    int forceMenu = 0;

    if (ovr != NULL && ovr[0] == '0') {
        g_launcherMode = 0;
    } else if (ovr != NULL && (ovr[0] == '1' || ovr[0] == '2')) {
        g_launcherMode = 1;
        forceMenu = ovr[0] == '1';
    } else {
        g_launcherMode = !automation;
    }

    if (g_launcherMode) {
        FILE *f;
        mp6_launcher_defaults();
        mp6_launcher_resolve_paths();
        f = mp6_fopen_utf8(g_configPath, "rb");
        if (f != NULL) {
            static char text[8192];
            size_t got = fread(text, 1, sizeof(text) - 1, f);
            int extra = fgetc(f);
            int readFailed = ferror(f);
            text[got] = '\0';
            fclose(f);
            if (readFailed || extra != EOF) {
                printf("[LAUNCHER] config rejected: file exceeds %zu bytes or could not be read completely\n",
                       sizeof(text) - 1);
            } else {
                if (mp6_launcher_parse_config(text)) {
                } else {
                    printf("[LAUNCHER] config rejected; defaults retained for this launch\n");
                }
            }
        } else {
        }
        /* Hand the six enhancement settings to the seam every consumer reads
         * (include/mp6_enhancements.h) as soon as they are known -- before
         * aurora_initialize, before HuMem sizing, before the mixer comes up.
         * The automation branch below deliberately does NOT do this: the
         * seam's own store stays retail there, which is the automation
         * contract stated in docs/TESTING.md. */
        mp6_launcher_publish_enh();
        g_shadowSoftSeen = mp6_shadow_soft_edges();
        /* Record backend and legacy-backend AA startup selections. */
        mp6_launcher_capture_initials();
        mp6_launcher_predecode_art();
        /* MP6_LAUNCHER=2 is a scripted run: never wait at the menu, whatever
         * the player's launcher.skip says (a phone run over adb sat there). */
        *outShowMenu = forceMenu ? 1 : (ovr != NULL && ovr[0] == '2') ? 0 : !g_cfg.skipLauncher;
    } else {
        *outShowMenu = 0;
    }
    fflush(stdout);
    return g_launcherMode;
}

/* 1 in automation/straight-boot mode (numeric tick-budget argv / --input-script
 * / MP6_AUTO_START_TICKS / MP6_LAUNCHER=0), 0 in interactive launcher mode.
 * Read by the tick throttle (aurora_bridge.c) to default automation runs to
 * free-run pacing -- a drive only needs to REACH a state, not run in real time.
 * Valid only after mp6_launcher_decide_mode() has run (main_native.c, before
 * the game loop -- so it is set well before the throttle's first-tick init). */
extern "C" int mp6_launcher_is_automation(void)
{
    return g_launcherMode ? 0 : 1;
}

extern "C" double mp6_launcher_cfg_tick_hz(void)
{
    return g_launcherMode ? g_cfg.tickHz : 0.0;
}

extern "C" void mp6_msm_apply_voice_limit(void);
extern "C" int mp6_heap_scale_restart_pending(void);
extern "C" void mp6_shadow_apply_quality(void);
extern "C" void mp6_fi_savestate_reset(void);
#ifdef MP6_AURORA_LIVE_AA
extern "C" void mp6_aurora_set_aa(unsigned samples, float ssaa, int fxaa);
#endif
static bool g_settingsPending = false;
static bool g_shadowPending = false;
static int g_aaPending = -1;

/* Both event drains call this before begin_frame, never from a UI callback
 * inside a render pass. Coalesce rapid changes to the latest selection. */
extern "C" void mp6_launcher_apply_pending_settings(void)
{
    if (g_settingsPending) {
        g_settingsPending = false;
        mp6_msm_apply_voice_limit();
    }
    if (g_shadowPending) {
        g_shadowPending = false;
        mp6_fi_savestate_reset();
        mp6_shadow_apply_quality();
    }
#ifdef MP6_AURORA_LIVE_AA
    if (g_aaPending >= 0) {
        const int aa = g_aaPending;
        g_aaPending = -1;
        mp6_fi_savestate_reset();
        mp6_aurora_set_aa(aa == MP6_AA_MSAA4X ? 4 : 1,
            aa == MP6_AA_SSAA15 ? 1.5f : aa == MP6_AA_SSAA2X ? 2.0f : 1.0f,
            aa == MP6_AA_FXAA);
        mp6_launcher_apply_upscaler(aa);
    }
#endif
}

/* Only device selection and legacy-backend render targets need a startup
 * snapshot. Heap ownership is tracked by the allocator itself. */
static char g_initialBackend[24];
static int g_initialMsaa = 1;
static float g_initialSsaa = 1.0f;

static int mp6_aa_to_msaa(int aa)
{
    return aa == MP6_AA_MSAA4X ? 4 : 1;
}

static float mp6_aa_to_ssaa(int aa)
{
    if (aa == MP6_AA_SSAA15) return 1.5f;
    if (aa == MP6_AA_SSAA2X) return 2.0f;
    return 1.0f;
}

/* Actual startup AA, including explicit environment overrides. Legacy
 * backends use these values to avoid stacking FXAA over MSAA/SSAA. */
static int   g_sessionMsaa = 1;
static float g_sessionSsaa = 1.0f;
static int   g_sessionPostAa = 0; /* 1 = FXAA is live right now */

extern "C" void mp6_launcher_note_session_aa(int msaa, float ssaa, int postAa)
{
    g_sessionMsaa = msaa;
    g_sessionSsaa = ssaa;
    g_sessionPostAa = postAa ? 1 : 0;
}

/* 1 when this session came up with an init-time AA mechanism (MSAA or SSAA)
 * already active -- i.e. FXAA cannot also be turned on without stacking. */
extern "C" int mp6_launcher_session_init_aa_active(void)
{
    return (g_sessionMsaa > 1 || g_sessionSsaa > 1.0f) ? 1 : 0;
}

/* Queue the complete live AA transaction when supported. Otherwise return
 * 1 only when the caller should update the legacy FXAA post-process. */
extern "C" int mp6_launcher_aa_apply_live(int aa)
{
    /* Presets also call this; a disabled individual row is not enough to
     * preserve explicit render overrides when a preset is selected. */
    for (const char *key : { "MP6_MSAA", "MP6_SSAA", "MP6_FXAA" }) {
        const char *value = getenv(key);
        if (value && *value) return 0;
    }
#ifdef MP6_AURORA_LIVE_AA
    g_aaPending = aa;
    return 0; /* the complete AA transaction is queued, including FXAA */
#else
    /* Upscalers change only the render size and present pass: live here too. */
    mp6_launcher_apply_upscaler(aa);
    if (aa != MP6_AA_FXAA) {
        g_sessionPostAa = 0;
        return 1;
    }
    if (mp6_launcher_session_init_aa_active()) {
        return 0; /* MSAA/SSAA owns this session -- restart-pending, not stacked */
    }
    g_sessionPostAa = 1;
    return 1;
#endif
}

static void mp6_launcher_capture_initials(void)
{
    snprintf(g_initialBackend, sizeof(g_initialBackend), "%s", g_cfg.backend);
    g_initialMsaa = mp6_aa_to_msaa(g_cfg.aa);
    g_initialSsaa = mp6_aa_to_ssaa(g_cfg.aa);

}

static AuroraBackend mp6_backend_from_id(const char *id)
{
    if (strcmp(id, "d3d12") == 0)    return BACKEND_D3D12;
    if (strcmp(id, "d3d11") == 0)    return BACKEND_D3D11;
    if (strcmp(id, "vulkan") == 0)   return BACKEND_VULKAN;
    if (strcmp(id, "metal") == 0)    return BACKEND_METAL;
    if (strcmp(id, "opengl") == 0)   return BACKEND_OPENGL;
    if (strcmp(id, "opengles") == 0) return BACKEND_OPENGLES;
    if (strcmp(id, "webgpu") == 0)   return BACKEND_WEBGPU;
    return BACKEND_AUTO;
}

extern "C" int mp6_launcher_cfg_backend(void)
{
    return g_launcherMode ? (int)mp6_backend_from_id(g_cfg.backend) : (int)BACKEND_AUTO;
}

extern "C" int mp6_launcher_cfg_vsync(void)
{
    return g_launcherMode ? g_cfg.vsync : 1;
}

/* The Bloom Chain Test (dev builds): -1 the platform's own chain, 0 RGB10A2
 * four-tap, 1 RGBA16Float nine-tap (aurora_set_bloom_chain). Release builds
 * and automation runs keep the platform's own; MP6_BLOOM_LEGACY sets that. */

/* The GPU Boost Test levers (include/mp6_gpu_boost.h): MP6_GPU_BOOST wins;
 * otherwise the dev-build setting, which release builds never read. Asked
 * every tick, so the override is parsed once. */

/* HDR output preference; MP6_HDR=0/1 overrides (automation stays SDR). Asked
 * every frame, so the override is read once. */
extern "C" int mp6_launcher_cfg_hdr(void)
{
    static const int envHdr = [] {
        const char *env = getenv("MP6_HDR");
        return (env && env[0]) ? (env[0] == '1') : -1;
    }();
    if (envHdr >= 0) return envHdr;
    return g_launcherMode ? g_cfg.hdr : 0;
}

/* Unlocked FPS smooth mode; -1 outside launcher mode (automation runs use
 * MP6_FI_SMOOTH or the build default). Read live every tick. */
extern "C" int mp6_launcher_cfg_smooth_frames(void)
{
    return g_launcherMode ? (g_cfg.smoothFrames ? 1 : 0) : -1;
}

/* Shadow Quality edges: -1 outside launcher mode (MP6_SHADOW_SOFT or default). */
extern "C" int mp6_launcher_cfg_shadow_soft(void)
{
    return g_launcherMode ? (g_cfg.shadowSoft ? 1 : 0) : -1;
}

extern "C" void mp6_launcher_apply_lighting(void)
{
    const char *env = getenv("MP6_PER_PIXEL_LIGHTING");
    const bool perPixel = env && *env ? atoi(env) != 0 : g_launcherMode && g_cfg.perPixelLighting;
    aurora_set_per_pixel_lighting(perPixel);
}

/* Launch-output selection, same launcher-mode-vs-automation-default shape as
 * the two accessors above. Automation answers "primary", which is the explicit
 * name for "leave the placement exactly as it was" -- so an automation run
 * that somehow reached the resolver still gets no change, and the resolver's
 * own early return means it does not even get here. */
extern "C" const char *mp6_launcher_cfg_display(void)
{
    return g_launcherMode ? g_cfg.display : "primary";
}

/* The remembered position, or 0 when there is none. Automation always answers
 * 0: a harness run must never inherit an interactive session's window
 * placement, or a scripted capture's geometry would depend on where the user
 * last dragged the window. */
extern "C" int mp6_launcher_cfg_window_pos(int *x, int *y)
{
    if (!g_launcherMode) return 0;
    if (g_cfg.windowX == -1 && g_cfg.windowY == -1) return 0;
    if (x != nullptr) *x = g_cfg.windowX;
    if (y != nullptr) *y = g_cfg.windowY;
    return 1;
}

/* The window as video.window_mode / window_scale want it, for its creation
 * (main_native.c), so it opens in its final mode instead of switching once it
 * is on screen. 0 in automation, and where the platform owns the window. */
extern "C" int mp6_launcher_cfg_window(int *fullscreen, unsigned *width, unsigned *height)
{
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    (void)fullscreen; (void)width; (void)height;
    return 0;
#else
    if (!g_launcherMode) return 0;
    *fullscreen = g_cfg.windowMode == MP6_WINMODE_FULLSCREEN;
    if (g_cfg.windowScale > 0.0f) {
        *width = (unsigned)(640.0f * g_cfg.windowScale + 0.5f);
        *height = (unsigned)(480.0f * g_cfg.windowScale + 0.5f);
    }
    return 1;
#endif
}

/* Records where the window ended up, for the NEXT launch. Called once, from
 * aurora_bridge.c's clean-shutdown path -- the launcher-mode guard lives here
 * rather than at the call site, matching every other accessor in this section,
 * so no caller can accidentally make an automation run write a config file. */
extern "C" void mp6_launcher_note_window_position(int x, int y)
{
    if (!g_launcherMode) return;
    if (g_cfg.windowX == x && g_cfg.windowY == y) return;
    g_cfg.windowX = x;
    g_cfg.windowY = y;
    mp6_launcher_config_save();
}

/* Project the resolved AA enum into Aurora's startup configuration.
 * Live changes use the frame-boundary transaction above. Widescreen,
 * interpolation and shadow consumers read the enhancement seam directly. */
extern "C" int mp6_launcher_cfg_msaa(void)
{
    return mp6_aa_to_msaa(mp6_enh_aa_mode());
}

/* Startup FXAA projection; live transitions use the AA transaction. */
extern "C" int mp6_launcher_cfg_post_aa(void)
{
    return mp6_enh_aa_mode() == MP6_ENH_AA_FXAA ? 1 : 0;
}

/* Anti-Aliasing P3 (SSAA): the resolved supersampling factor
 * (AuroraConfig.ssaa). Restart-pending like msaa -- read once at
 * aurora_initialize (main_native.c). Desktop-only: the SSAA rows never appear
 * on Android, so the resolved mode is never an SSAA value there, and
 * main_native.c only forwards this off __ANDROID__ anyway. */
extern "C" float mp6_launcher_cfg_ssaa(void)
{
    return mp6_aa_to_ssaa(mp6_enh_aa_mode());
}

/* =======================================================================
 * 5. Applying settings.
 * ======================================================================= */

static SDL_Window *g_window;

static void mp6_launcher_apply_display(void)
{
    if (g_window == NULL) return;

#ifdef __ANDROID__
    /* Desktop window preferences must never exit Android immersive mode.
     * Content aspect/letterboxing is controlled independently by the renderer. */
    SDL_SetWindowFullscreen(g_window, true);
    return;
#elif defined(__EMSCRIPTEN__)
    /* The canvas fills the page (SDL_WINDOW_FILL_DOCUMENT); window size and
     * fullscreen preferences are the browser's, not ours. */
    return;
#else
    if (g_cfg.windowMode == MP6_WINMODE_FULLSCREEN) {
        SDL_SetWindowFullscreen(g_window, true); /* SDL3: borderless desktop fullscreen */
    } else {
        SDL_SetWindowFullscreen(g_window, false);
        if (g_cfg.windowScale > 0.0f) {
            int w = (int)(640.0f * g_cfg.windowScale + 0.5f);
            int h = (int)(480.0f * g_cfg.windowScale + 0.5f);
            SDL_SetWindowSize(g_window, w, h);
        }
    }

    /* Window shape only (the content fit happens before GameMain).
         * MP6_FREE_ASPECT wins either way. */
    /* Widescreen means a freely resizable window, so it wins over the saved 4:3
         * lock (which stays saved for when widescreen is turned off). */
    if (getenv("MP6_FREE_ASPECT") == NULL) {
        /* MP6_WIDESCREEN forces the free window shape too; otherwise SDL shrank a
                 * wide window to 4:3 (2200x720 -> 960x720). */
        const char *forceWide = getenv("MP6_WIDESCREEN");
        int envWide = (forceWide != NULL && forceWide[0] != '\0' && forceWide[0] != '0');
        /* The same three terms as mp6_widescreen_enabled(), so window and render
                 * agree. g_cfg.widescreen is read directly because the settings row writes
                 * it before cfg_save republishes to the seam. */
        if (g_cfg.widescreen || mp6_enh_widescreen() || envWide) {
            SDL_SetWindowAspectRatio(g_window, 0.0f, 0.0f);
        } else {
            SDL_SetWindowAspectRatio(g_window, 4.0f / 3.0f, 4.0f / 3.0f);
        }
    }
#endif
}

/* Menu music and menu sounds are not mixed by the game, so they take the
 * master volume and their own share directly. */
static float mp6_menu_music_gain(void)
{
    return (float)g_cfg.masterVolume / 100.0f * (float)g_cfg.musicVolume / 100.0f;
}

static float mp6_menu_sound_gain(void)
{
    return (float)g_cfg.masterVolume / 100.0f * (float)g_cfg.sfxVolume / 100.0f;
}

static void mp6_launcher_apply_volume(void)
{
    mp6_audio_set_master_gain((float)g_cfg.masterVolume / 100.0f);
    mp6_msm_set_user_gains((float)g_cfg.musicVolume / 100.0f, (float)g_cfg.sfxVolume / 100.0f);
    mp6::audio::set_menu_sound_gain(mp6_menu_sound_gain());
}

/* Content-root override validation uses the same parser and mandatory-file
 * manifest as the runtime DVD layer. This keeps a malformed/partial FST from
 * becoming "ready" in the launcher and crashing later in GameMain. */
static int mp6_launcher_validate_root(const char *root, char *err, size_t errn)
{
    if (root[0] == '\0') { if (errn) err[0] = '\0'; return 0; }
    if (!mp6_dvd_validate_disc_root(root, err, errn)) return -1;
    if (!mp6_disc_art_read(root, nullptr)) {
        if (errn) snprintf(err, errn, "Link your USA disc again to update the game graphics.");
        return -1;
    }
    return 1;
}

static void mp6_prepare_game_menu();

extern "C" void mp6_launcher_apply_game_settings(void)
{
    if (!g_launcherMode) return;

    /* The throttle reads config directly. Never manufacture an environment
     * override: that made the Free-Run control disable itself after boot. */
    mp6_tick_rate_refresh();

    if (g_cfg.contentRoot[0] != '\0') {
        char err[1200];
        if (mp6_launcher_validate_root(g_cfg.contentRoot, err, sizeof(err)) > 0) {
            char files[1100], fst[1100];
            if (mp6_path_join_checked(files, sizeof(files), g_cfg.contentRoot, "files") != 0 ||
                mp6_path_join_checked(fst, sizeof(fst), g_cfg.contentRoot, "sys/fst.bin") != 0 ||
                mp6_dvd_set_root_override(files, fst) != 0) {
                printf("[LAUNCHER] configured game.content_root paths are too long -- using automatic resolution\n");
            }
        } else {
            printf("[LAUNCHER] configured game.content_root failed validation (%s) -- using automatic resolution\n", err);
        }
    }

    mp6_launcher_apply_volume();
    mp6_prepare_game_menu();
    fflush(stdout);
}

/* =======================================================================
 * 6. Content-root state cache (revalidated on demand, not per frame --
 * validation hits the filesystem).
 * ======================================================================= */

static int g_rootState = -2;       /* -2 unprobed; else the validation result for the CONFIGURED root */
static int g_autoRootOk = 0;
static char g_autoRoot[1200];
static unsigned g_contentStateGeneration = 0;
/* Audio callers use this stable storage for both SFX and music updates; a
 * content-state refresh is the root invalidation boundary. */
static std::string g_menuMusicRoot;
static unsigned g_menuMusicRootGeneration = ~0u;

static void mp6_recover_known_content_roots(void)
{
    if (g_cfg.contentRoot[0] != '\0') {
        mp6_import_recover_disc_root(g_cfg.contentRoot);
    }
#ifdef __ANDROID__
    {
        const char *bases[] = { SDL_GetAndroidExternalStoragePath(), SDL_GetAndroidInternalStoragePath() };
        for (const char *base : bases) {
            if (base != nullptr && base[0] != '\0') {
                char root[1200];
                if (mp6_path_join_checked(root, sizeof(root), base, "mp6/GP6E01") == 0) {
                    mp6_import_recover_disc_root(root);
                }
            }
        }
    }
#else
    {
        const char *base = SDL_GetBasePath();
        if (base != nullptr && base[0] != '\0') {
            char root[1200];
            if (mp6_path_join_checked(root, sizeof(root), base, "content/GP6E01") == 0) {
                mp6_import_recover_disc_root(root);
            }
        }
    }
#endif
}

static void mp6_refresh_content_state(void)
{
    mp6_recover_known_content_roots();
    mp6_dvd_rescan_root(); /* an import may have just created the auto root */
    char err[1200];
    g_rootState = mp6_launcher_validate_root(g_cfg.contentRoot, err, sizeof(err));
    g_autoRootOk = mp6_dvd_probe_root(g_autoRoot, sizeof(g_autoRoot)) != 0;
    ++g_contentStateGeneration;
}

/* C-side probe for main_native.c's onboarding
 * decision -- "is bootable game content actually present right now?".
 * Launcher mode only by contract (call after mp6_launcher_decide_mode said
 * launcher); automation boots never consult it, so the L1 zero-[LAUNCHER]
 * byte-compat contract is untouched. Forces a fresh probe: this is the
 * boot-time re-validation the onboarding flow specifies. */
extern "C" int mp6_launcher_content_ready(void)
{
    if (!g_launcherMode) return 1; /* automation: never gate the boot */
    mp6_refresh_content_state();
    return g_rootState > 0 || (g_rootState == 0 && g_autoRootOk);
}

/* Resolves the active files root (configured override if valid, else the
 * auto-detected one) into buf; returns 0 on failure. */
static int mp6_active_files_root(char *buf, size_t n)
{
    char err[8];
    if (g_cfg.contentRoot[0] != '\0' && mp6_launcher_validate_root(g_cfg.contentRoot, err, sizeof(err)) > 0) {
        return mp6_path_join_checked(buf, n, g_cfg.contentRoot, "files") == 0;
    }
    return mp6_dvd_probe_root(buf, n) != 0;
}

static const std::string &mp6_menu_music_root()
{
    if(g_rootState==-2)mp6_refresh_content_state();
    if(g_menuMusicRootGeneration!=g_contentStateGeneration){
        char root[1200]{};
        if(g_rootState>0)mp6_path_join_checked(root,sizeof(root),g_cfg.contentRoot,"files");
        else if(g_rootState==0&&g_autoRootOk)mp6_path_copy_checked(root,sizeof(root),g_autoRoot);
        if(g_menuMusicRoot!=root)g_menuMusicRoot=root;
        g_menuMusicRootGeneration=g_contentStateGeneration;
    }
    return g_menuMusicRoot;
}

/* =======================================================================
 * 7. Wordmark, decoded at runtime from the user's disc (no art in the repo),
 * served as "mp6tex://wordmark".
 *
 * data/title.bin (big-endian): an entry offset table at +4; each entry is
 * {rawLen, decodeType, payload}, decodeType 7 = zlib {unused, compLen,
 * stream}. Entries 0x13-0x15 are the title HSFs; the bitmap section (index 9)
 * has 32-byte records with GC-tiled pixels at secBase + num * 32.
 * "mp6_title_e" is 432x128 RGB5A3, "mario_ex" 384x384.
 * ======================================================================= */

struct Mp6LogoAssets {
    bool tried;
    unsigned char *wordmarkRgba; /* malloc'd once, retained for process lifetime */
    int wordmarkW, wordmarkH;
};
static Mp6LogoAssets g_logo;

static unsigned mp6_be32(const unsigned char *p) { return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | (unsigned)p[3]; }
static unsigned mp6_be16(const unsigned char *p) { return ((unsigned)p[0] << 8) | (unsigned)p[1]; }

/* RGB5A3 (GX_TF_RGB5A3): 4x4 texel tiles of big-endian u16. MSB set =
 * opaque RGB555; clear = A3RGB444. Matches tools/gc_tex_decode.py and the
 * GX hardware exactly. */
static void mp6_decode_rgb5a3(const unsigned char *src, int w, int h, unsigned char *rgba)
{
    const unsigned char *p = src;
    for (int ty = 0; ty < h; ty += 4) {
        for (int tx = 0; tx < w; tx += 4) {
            for (int i = 0; i < 16; i++, p += 2) {
                int x = tx + (i & 3), y = ty + (i >> 2);
                if (x >= w || y >= h) continue;
                unsigned v = mp6_be16(p);
                unsigned char *o = rgba + (size_t)(y * w + x) * 4;
                if (v & 0x8000) {
                    unsigned r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
                    o[0] = (unsigned char)((r << 3) | (r >> 2));
                    o[1] = (unsigned char)((g << 3) | (g >> 2));
                    o[2] = (unsigned char)((b << 3) | (b >> 2));
                    o[3] = 255;
                } else {
                    unsigned a = (v >> 12) & 7, r = (v >> 8) & 15, g = (v >> 4) & 15, b = v & 15;
                    o[0] = (unsigned char)(r * 17);
                    o[1] = (unsigned char)(g * 17);
                    o[2] = (unsigned char)(b * 17);
                    o[3] = (unsigned char)((a << 5) | (a << 2) | (a >> 1));
                }
            }
        }
    }
}

/* Inflates archive entry `idx` of title.bin (NULL on any mismatch); caller
 * frees. Reads only the bytes it needs (the file is ~2 MB). */
static unsigned char *mp6_titlebin_entry(FILE *f, int idx, unsigned *outLen)
{
    unsigned char hdr[8], word[4];
    if (fseek(f, 0, SEEK_SET) != 0 || fread(word, 1, 4, f) != 4) return NULL;
    unsigned count = mp6_be32(word);
    if ((unsigned)idx >= count || count > 4096) return NULL;
    if (fseek(f, 4 + idx * 4, SEEK_SET) != 0 || fread(word, 1, 4, f) != 4) return NULL;
    unsigned entryOfs = mp6_be32(word);
    if (fseek(f, (long)entryOfs, SEEK_SET) != 0 || fread(hdr, 1, 8, f) != 8) return NULL;
    unsigned rawLen = mp6_be32(hdr);
    unsigned decType = mp6_be32(hdr + 4);
    if (rawLen == 0 || rawLen > 64u * 1024u * 1024u) return NULL;

    if (decType == 7) { /* HU_DECODE_TYPE_ZLIB */
        unsigned char zhdr[8];
        if (fread(zhdr, 1, 8, f) != 8) return NULL;
        unsigned compLen = mp6_be32(zhdr + 4);
        if (compLen == 0 || compLen > 64u * 1024u * 1024u) return NULL;
        unsigned char *comp = (unsigned char *)malloc(compLen);
        unsigned char *raw = (unsigned char *)malloc(rawLen);
        if (comp == NULL || raw == NULL) { free(comp); free(raw); return NULL; }
        if (fread(comp, 1, compLen, f) != compLen) { free(comp); free(raw); return NULL; }
        uLongf dstLen = rawLen;
        int zr = uncompress(raw, &dstLen, comp, compLen);
        free(comp);
        if (zr != Z_OK || dstLen != rawLen) { free(raw); return NULL; }
        *outLen = rawLen;
        return raw;
    }
    if (decType == 0) { /* HU_DECODE_TYPE_NONE */
        unsigned char *raw = (unsigned char *)malloc(rawLen);
        if (raw == NULL) return NULL;
        if (fread(raw, 1, rawLen, f) != rawLen) { free(raw); return NULL; }
        *outLen = rawLen;
        return raw;
    }
    return NULL; /* other decode types don't occur for the title HSFs */
}

/* Finds bitmap `name` (RGB5A3 only) in an inflated HSF blob; returns a
 * malloc'd RGBA8 buffer (caller frees/retains) or NULL. */
static unsigned char *mp6_hsf_find_rgb5a3(const unsigned char *blob, unsigned len, const char *name, int *outW, int *outH)
{
    Mp6LauncherRgb5a3View view;
    unsigned char *rgba;
    if (!mp6_launcher_hsf_find_rgb5a3_view(blob, len, name, &view)) return NULL;
    rgba = (unsigned char *)malloc((size_t)view.width * (size_t)view.height * 4u);
    if (rgba == NULL) return NULL;
    mp6_decode_rgb5a3(view.pixels, view.width, view.height, rgba);
    *outW = view.width;
    *outH = view.height;
    return rgba;
}

/* Sets the interactive window title. Launcher mode only; automation keeps
 * aurora's own appName title untouched (test tooling finds windows by it). */
static void mp6_window_brand(void)
{
    if (g_window != NULL) {
        SDL_SetWindowTitle(g_window, "Starlit Party");
    }
}

static void mp6_window_icon_from_wordmark(const unsigned char *rgba, int w, int h)
{
#ifdef _WIN32
    /* Windows uses the app icon embedded in the exe (packaging/windows/mp6.rc,
     * selected via SDL_HINT_WINDOWS_INTRESOURCE_ICON in main_native.c). */
    (void)rgba; (void)w; (void)h;
#else
    /* The '6'+star art occupies the wordmark's right end; crop a square
     * region there for the window icon. */
    if (g_window == NULL || w < 128 || h < 128) return;
    const int side = 120;
    int x0 = w - side - 4;
    int y0 = (h - side) / 2;
    static unsigned char icon[120 * 120 * 4];
    for (int y = 0; y < side; y++) {
        memcpy(icon + (size_t)y * side * 4, rgba + ((size_t)(y0 + y) * w + x0) * 4, (size_t)side * 4);
    }
    SDL_Surface *surf = SDL_CreateSurfaceFrom(side, side, SDL_PIXELFORMAT_RGBA32, icon, side * 4);
    if (surf != NULL) {
        SDL_SetWindowIcon(g_window, surf);
        SDL_DestroySurface(surf);
    }
#endif
}

static void mp6_logo_ensure(void)
{
    if (g_logo.tried) return;
    g_logo.tried = true;

    char filesRoot[1100];
    if (!mp6_active_files_root(filesRoot, sizeof(filesRoot))) {
        printf("[LAUNCHER] wordmark: no valid game content root -- using text fallback\n");
        fflush(stdout);
        return;
    }
    char binPath[1200];
    if (mp6_path_join_checked(binPath, sizeof(binPath), filesRoot, "data/title.bin") != 0) {
        printf("[LAUNCHER] wordmark: content path is too long -- using text fallback\n");
        fflush(stdout);
        return;
    }
    FILE *f = mp6_fopen_utf8(binPath, "rb");
    if (f == NULL) {
        printf("[LAUNCHER] wordmark: %s not found -- using text fallback\n", binPath);
        fflush(stdout);
        return;
    }

    /* The title-scene HSF is entry 0x14 today; scan its neighbors too so
     * a layout shift degrades to a scan. */
    static const int kTitleEntries[] = { 0x14, 0x13, 0x15 };
    for (size_t e = 0; e < sizeof(kTitleEntries) / sizeof(kTitleEntries[0]); e++) {
        if (g_logo.wordmarkRgba != NULL) break;
        unsigned blobLen = 0;
        unsigned char *blob = mp6_titlebin_entry(f, kTitleEntries[e], &blobLen);
        if (blob == NULL) continue;

        if (g_logo.wordmarkRgba == NULL) {
            int w = 0, h = 0;
            unsigned char *rgba = mp6_hsf_find_rgb5a3(blob, blobLen, "mp6_title_e", &w, &h);
            if (rgba != NULL) {
                g_logo.wordmarkRgba = rgba; /* retained: the RmlUi provider serves from it */
                g_logo.wordmarkW = w;
                g_logo.wordmarkH = h;
                mp6_window_icon_from_wordmark(rgba, w, h);
            }
        }
        free(blob);
    }
    fclose(f);
    if (g_logo.wordmarkRgba == NULL) {
        printf("[LAUNCHER] wordmark: mp6_title_e not found in %s -- using text fallback\n", binPath);
    }
    fflush(stdout);
}

/* RmlUi runtime-texture provider: serves the decoded disc art to the
 * documents as mp6tex://wordmark. */
static void mp6_register_texture_provider(void)
{
    aurora::rmlui::register_texture_provider("mp6tex", [](std::string_view name) -> std::optional<aurora::rmlui::RuntimeTexture> {
        mp6_logo_ensure();
        if (name == "mp6tex://wordmark" || name == "wordmark") {
            if (g_logo.wordmarkRgba == NULL) return std::nullopt;
            return aurora::rmlui::RuntimeTexture {
                (uint32_t)g_logo.wordmarkW, (uint32_t)g_logo.wordmarkH,
                std::span<const std::byte>((const std::byte *)g_logo.wordmarkRgba,
                                           (size_t)g_logo.wordmarkW * g_logo.wordmarkH * 4),
                false,
            };
        }
        return std::nullopt;
    });
}

/* =======================================================================
 * 8. Resource resolution ([MP6]): res/ under the CWD if present (the
 * documented run-from-repo-root workflow), else next to the exe (build.py
 * stages a copy there for double-click runs).
 * ======================================================================= */

static char g_resBase[1200];

static const char *mp6_resource_base(void)
{
    if (g_resBase[0] != '\0') return g_resBase;

#ifdef __ANDROID__
    /* Android: res/ ships as APK assets, so keep paths relative; SDL_IOFromFile
         * opens them from the asset system (and main_native.c clears
         * resourcesPath so Aurora adds no "./"). */
    if (mp6_path_copy_checked(g_resBase, sizeof(g_resBase), "res") != 0) return NULL;
    return g_resBase;
#else
    char probe[1400];
    SDL_PathInfo info;

    if (mp6_path_copy_checked(probe, sizeof(probe), "res/rml/window.rcss") != 0) return NULL;
    if (SDL_GetPathInfo(probe, &info) && info.type == SDL_PATHTYPE_FILE) {
        char abs[1200];
#ifdef _WIN32
        if (mp6_fullpath_utf8(abs, sizeof(abs), "res") == 0) {
            if (mp6_path_copy_checked(g_resBase, sizeof(g_resBase), abs) != 0) return NULL;
        } else
#endif
            if (mp6_path_copy_checked(g_resBase, sizeof(g_resBase), "res") != 0) return NULL;
    } else {
        const char *base = SDL_GetBasePath();
        if (mp6_path_join_checked(g_resBase, sizeof(g_resBase), base != NULL ? base : "", "res") != 0) {
            return NULL;
        }
    }
    for (char *p = g_resBase; *p; p++) {
        if (*p == '\\') *p = '/';
    }
    return g_resBase;
#endif /* __ANDROID__ */
}

namespace mp6::ui {

const char *resource_base() { return mp6_resource_base(); }
}

/* The storybook's art is 16 MB of PNG, and decoding it one image after another
 * was most of the wait for the first menu frame. Start it on worker threads as
 * soon as the launch is known to be interactive, while the graphics device
 * comes up (SettingsWindow::preload_resources collects it). */
static void mp6_launcher_predecode_art(void)
{
#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
    std::vector<std::string> sources;
    for (const auto &sprite : mp6::ui::storybook_art::sprites) {
        sources.push_back(
            mp6::ui::resource_path(std::string("menu/storybook/") + sprite.name + ".png").generic_string());
    }
    aurora::rmlui::predecode_images(sources);
#endif
}

namespace mp6::ui {

void format_document_source(const char *raw, char *out, size_t n)
{
    /* Replace every `"res/` attribute-value prefix with `"<abs-base>/` --
     * keeps the ripped RML document sources byte-close to partyboard's
     * while loading from wherever our res/ actually is. */
    const char *base = mp6_resource_base();
    size_t o = 0;
    for (const char *p = raw; *p && o + 1 < n;) {
        if (p[0] == '"' && strncmp(p, "\"res/", 5) == 0) {
            int wrote = snprintf(out + o, n - o, "\"%s/", base);
            if (wrote < 0 || (size_t)wrote >= n - o) break;
            o += (size_t)wrote;
            p += 5;
        } else {
            out[o++] = *p++;
        }
    }
    out[o] = '\0';
}

/* --- state accessors for the ripped UI --- */

Mp6LauncherConfig &cfg() { return g_cfg; }
/* Every settings row saves through here, so this is the one place a live
 * change has to be republished to the Enhancements seam -- a consumer reading
 * mp6_enh_*() mid-session sees the row the user just moved, not the value the
 * config had at boot. */
void cfg_save()
{
    const int oldShadow = mp6_enh_shadow_quality();
    const int oldVoices = mp6_enh_sfx_voices();
    mp6_launcher_publish_enh();
    mp6_launcher_apply_lighting();
    g_shadowPending |= oldShadow != mp6_enh_shadow_quality();
    {
        const int soft = mp6_shadow_soft_edges();
        g_shadowPending |= g_shadowSoftSeen >= 0 && soft != g_shadowSoftSeen;
        g_shadowSoftSeen = soft;
    }
    g_settingsPending |= oldVoices != mp6_enh_sfx_voices();
    mp6_launcher_config_save();
}
int enh_preset_current()
{
#if defined(_WIN32) && !defined(MP6_SETTINGS_TOUCH_QA)
    if (g_cfg.rtShadows || g_cfg.rtGi || g_cfg.rtPbr || g_cfg.rtAo) return MP6_ENH_PRESET_CUSTOM;
#endif
    const Mp6EnhValues values = mp6_launcher_enh_values_of(g_cfg);
    const int preset = mp6_enh_preset_derive(&values);
    if (preset == MP6_ENH_PRESET_CUSTOM) return preset;
    Mp6EnhPresetExtras extras;
    mp6_enh_preset_extras(preset, &extras);
    return (g_cfg.perPixelLighting != 0) == (extras.perPixelLighting != 0) ? preset : MP6_ENH_PRESET_CUSTOM;
}
void enh_preset_apply(int preset)
{
    Mp6EnhValues v;
    mp6_enh_preset_values(preset, &v);
    Mp6EnhPresetExtras extras;
    mp6_enh_preset_extras(preset, &extras);
    if (extras.bestNativeAa) {
        /* The best native-resolution AA this GPU runs (their probes finish
         * shortly after startup); FXAA where there is none. */
        const uint32_t supported = aurora_upscalers_supported();
        if (supported & (1u << AURORA_UPSCALER_DLSS)) v.aa = MP6_ENH_AA_DLAA;
        else if (supported & (1u << AURORA_UPSCALER_XESS)) v.aa = MP6_ENH_AA_XESS_NATIVE;
        else if (supported & (1u << AURORA_UPSCALER_FSR)) v.aa = MP6_ENH_AA_FSR_NATIVE;
    }
    mp6_launcher_enh_store(&v);
    /* The picture settings outside the enhancements block follow the tier's
     * extras (mp6_enh_preset_extras; phones have their own). */
    g_cfg.perPixelLighting = extras.perPixelLighting;
#if defined(_WIN32) && !defined(MP6_SETTINGS_TOUCH_QA)
    g_cfg.rtShadows = 0;
    g_cfg.rtGi = 0;
    g_cfg.rtPbr = 0;
    g_cfg.rtAo = 0;
#endif
    g_cfg.anisotropy = extras.anisotropy;
    g_cfg.textureUpscale = extras.textureUpscale;
    g_cfg.shadowSoft = 1;
}
/* Only genuinely latched resources can require a restart. Heap readiness is
 * queried without latching, so changes before Play never cause a false prompt. */
bool restart_pending()
{
    const bool heapPending = mp6_heap_scale_restart_pending() != 0;
    const bool backendPending = strcmp(g_cfg.backend, g_initialBackend) != 0;
#ifdef MP6_AURORA_LIVE_AA
    return backendPending || heapPending;
#else
    return backendPending || heapPending || mp6_aa_to_msaa(g_cfg.aa) != g_initialMsaa ||
        mp6_aa_to_ssaa(g_cfg.aa) != g_initialSsaa ||
        (g_cfg.aa == MP6_AA_FXAA ? 1 : 0) != g_sessionPostAa;
#endif
}
void apply_display() { mp6_launcher_apply_display(); }
void apply_volume() { mp6_launcher_apply_volume(); }
bool content_ready() { if (g_rootState == -2) mp6_refresh_content_state(); return g_rootState > 0 || (g_rootState == 0 && g_autoRootOk); }
void refresh_content_state() { mp6_refresh_content_state(); }
/* Imports made before 2026-10-18 left movie/ out, so minigame instructions
 * show a still picture where the preview should play. Asked through the host
 * file layer, which also covers the web build's disc image (no folder). */
bool content_missing_movies()
{
    char filesRoot[1024];
    char movie[1024];
    if (!content_ready() || !mp6_active_files_root(filesRoot, sizeof(filesRoot)) ||
        mp6_path_join_checked(movie, sizeof(movie), filesRoot, "movie/m601.thp") != 0) {
        return false;
    }
    Mp6HostFile *file = mp6_host_file_open(movie);
    const bool present = file != nullptr && mp6_host_file_size(file) > 0;
    if (file != nullptr) mp6_host_file_close(file);
    return !present;
}
/* "0.5.0-rc7 (40160, 3916859)"; just the commit when the build passed no
 * VERSION/VERSION_CODE (tools/build.py mp6_port_release_defines). */
const char *port_version() {
#if defined(MP6_PORT_RELEASE) && defined(MP6_PORT_VERSION_CODE)
#define MP6_PORT_STR2(x) #x
#define MP6_PORT_STR(x) MP6_PORT_STR2(x)
    return MP6_PORT_RELEASE " (" MP6_PORT_STR(MP6_PORT_VERSION_CODE) ", " MP6_PORT_VERSION ")";
#else
    return MP6_PORT_VERSION;
#endif
}
const char *save_dir_abs() { return g_saveDirAbs; }

static bool s_playRequested = false;
static bool s_quitRequested = false;
void request_play() { s_playRequested = true; }
void request_quit() { s_quitRequested = true; }
bool play_requested() { return s_playRequested; }
bool quit_requested() { return s_quitRequested; }

bool wordmark_available() { mp6_logo_ensure(); return g_logo.wordmarkRgba != NULL; }

} // namespace mp6::ui

/* =======================================================================
 * 9. UI bootstrap + the pre-boot menu loop + the in-game overlay hook.
 * ======================================================================= */

static bool g_uiReady = false;

/* Boot-time display apply (main_native.c, launcher mode only) -- also
 * bootstraps the RmlUi UI stack (fonts + persistent Overlay document +
 * texture provider), so `launcher.skip` boots still get the styled FPS
 * chip. Launcher mode only: automation windows never touch any of this. */
extern "C" void mp6_launcher_apply_display_settings(void *sdlWindowPtr)
{
    if (!g_launcherMode) return;
    g_window = (SDL_Window *)sdlWindowPtr;
    mp6_launcher_apply_display();
    mp6_window_brand();

    mp6_register_texture_provider();
    g_uiReady = mp6::ui::initialize();
    if (!g_uiReady) {
        printf("[LAUNCHER] RmlUi UI stack unavailable (context/fonts) -- menu will be skipped\n");
        fflush(stdout);
        return;
    }
    /* Passive overlay document (FPS chip + toasts), alive for the whole
     * process -- their portmain pushes Overlay the same way. */
    mp6::ui::push_document(std::make_unique<mp6::ui::Overlay>(), true, true);
}

/* The document stack owns a single in-game book. The launcher and skip path
 * both reach this point after the player has finished changing preferences. */
static mp6::ui::SettingsWindow *g_gameMenu; /* owned by the ui document stack; never closed */
static std::unique_ptr<mp6::audio::MenuMusic> g_gameMenuMusic;

static void mp6_prepare_game_menu()
{
    if (!g_uiReady || g_gameMenu) return;
    // The linked files are fixed for the session. Later volume changes
    // update the cue streams directly through mp6_launcher_apply_volume.
    mp6::audio::update_menu_sounds(mp6_menu_music_root().c_str(), mp6_menu_sound_gain());
    auto menu = std::make_unique<mp6::ui::SettingsWindow>(false, 0, /*inGame=*/true);
    menu->prepare_for_game();
    g_gameMenu = menu.get();
    mp6::ui::push_document(std::move(menu), /*show=*/false);
    mp6::ui::show_menu_notification();
}

extern "C" long mp6_tick_count; /* include/mp6_boot.h */
namespace mp6::ui {
}

extern "C" void mp6_launcher_frame_overlay(void)
{
    if (!g_launcherMode || !g_uiReady || !g_gameMenu) return;
    /* Savestate feedback: a queued save/load was serviced at the frame
     * boundary -- surface the outcome as a toast (the Save States page's
     * own labels refresh via mp6_savestate_ui_generation()). */
    {
        int wasSave = 0, result = 0;
        if (mp6_savestate_take_last_result(&wasSave, &result)) {
            Rml::String content;
            if (result == MP6_SAVESTATE_OK) {
                content = wasSave ? "State saved." : "State loaded.";
            } else if (result == MP6_SAVESTATE_ERR_BINARY_MISMATCH) {
                content = "Incompatible (other build).";
            } else {
                content = mp6_savestate_strerror(result);
            }
            mp6::ui::push_toast({
                .type = "savestate",
                .title = wasSave ? "Save State" : "Load State",
                .content = content,
                .duration = std::chrono::seconds(4),
            });
        }
    }
    mp6::ui::update();
    if(g_gameMenu->visible()) {
        if(!g_gameMenuMusic)g_gameMenuMusic=std::make_unique<mp6::audio::MenuMusic>();
        g_gameMenuMusic->update(mp6_menu_music_root().c_str(),mp6_menu_music_gain());
        // Never silence gameplay when no usable bank/device is available.
        mp6_audio_set_menu_override(g_gameMenuMusic->playing());
    } else if (g_gameMenuMusic) {
        g_gameMenuMusic.reset();
        mp6_audio_set_menu_override(0);
    }
}

/* UI teardown before aurora_shutdown: otherwise the CRT destroys the static
 * document stacks after RmlUi already freed them (a crash at exit). No-op in
 * automation. */
extern "C" void mp6_launcher_ui_teardown(void)
{
    mp6_ao_shutdown(); /* also needed in automation, where there is no UI */
    mp6_scene_post_shutdown();
    if (!g_uiReady) return;
    g_gameMenuMusic.reset();
    mp6::audio::shutdown_menu_sounds();
    mp6_audio_set_menu_override(0);
    g_gameMenu = nullptr; /* owned by the stack being cleared */
    mp6::ui::shutdown();
    g_uiReady = false;
}

/* Toggle the in-game menu (F10 via aurora_bridge.c's event pump; the
 * Android touch overlay's gear button). Inert in automation mode and
 * while the launcher is active. */
extern "C" void mp6_launcher_toggle_menu(void)
{
    if (!g_launcherMode || !g_uiReady || g_gameMenu == nullptr) return;
    g_gameMenu->toggle();
}

/* Is ANY launcher UI document visible right now? Consumed by the freecam
 * input collector (suspend flying while menus are up) and the Android
 * touch overlay (hide the pad controls under the menu -- their input is
 * PADBlockInput()ed anyway). Automation mode: always 0. */
extern "C" int mp6_launcher_menu_visible(void)
{
    if (!g_launcherMode || !g_uiReady) return 0;
    return mp6::ui::any_document_visible() ? 1 : 0;
}

// Queried on the game thread with the frame thread parked. Input ownership
// ends on Back, but the book remains on screen until its last exit frame.
extern "C" int mp6_launcher_menu_presenting(void)
{
    if (!g_launcherMode || !g_uiReady) return 0;
    return (g_gameMenu && g_gameMenu->presenting()) || mp6::ui::any_document_visible();
}

/* Game-time SDL event forward into the ripped UI framework (gamepad ->
 * RmlUi nav keys, the R+Start menu chord, the 3-finger menu tap,
 * controller connect/disconnect toasts). The pre-boot menu loop already
 * forwards its own events; this is the same call for in-game frames.
 * Mouse/keyboard/touch reach the RmlUi CONTEXT through aurora's own
 * process_event -> rmlui::handle_event regardless -- this adds only the
 * mp6::ui layer's own handling on top, exactly like the pre-boot loop. */
extern "C" void mp6_launcher_forward_sdl_event(const SDL_Event *ev)
{
    if (!g_launcherMode || !g_uiReady || ev == NULL) return;
    mp6::ui::handle_event(*ev);
}

extern "C" int mp6_launcher_run_menu(void *sdlWindowPtr)
{
    bool quit = false;

    g_window = (SDL_Window *)sdlWindowPtr; /* display settings already applied by main_native.c */

    if (!g_uiReady) {
        /* Fonts/context missing (res/ not staged?) -- boot rather than
         * strand the user in an undrawable menu. */
        printf("[LAUNCHER] menu unavailable (UI stack not initialized) -- booting directly\n");
        fflush(stdout);
        return 0;
    }

    /* Prelaunch::show validates the content root (a walk of the disc's files). */
    mp6::ui::push_document(std::make_unique<mp6::ui::Prelaunch>(), true);
    mp6::audio::MenuMusic music;


    while (!mp6::ui::play_requested() && !quit) {
        mp6::audio::update_menu_sounds(mp6_menu_music_root().c_str(),mp6_menu_sound_gain());
        const AuroraEvent *event = aurora_update();
        /* The cross-output flip's second half, at this loop's own drain
         * boundary. Same reason this loop needs its own observer hook below:
         * it never goes through mp6_dispatch_aurora_events, so without this a
         * crossing detected while the pre-boot menu is up would issue the
         * flip's first Configure and never its second -- leaving the session
         * running at the other sync mode. */
        mp6_display_pump_pending_reconfigure();
        while (event != NULL && event->type != AURORA_NONE) {
            if (event->type == AURORA_EXIT) quit = true;
            if (event->type == AURORA_SDL_EVENT) {
                mp6::ui::handle_event(event->sdl);
                /* The SECOND swapchain-follow hook site. This loop has its own
                 * event walk and never goes through
                 * mp6_dispatch_aurora_events, so without this a drag across
                 * outputs while the pre-boot menu is up would not be followed
                 * and the surface would stay pinned to the launch output for
                 * the whole session. */
                mp6_display_note_sdl_event(&event->sdl);
            }
            ++event;
        }
        if (mp6::ui::quit_requested()) quit = true;

        // Cached validation is refreshed by content selection/import, not by
        // every audio refill. Empty/invalid roots never start disc music.
        if(!quit&&!mp6::ui::play_requested())music.update(mp6_menu_music_root().c_str(),mp6_menu_music_gain());

        if (aurora_begin_frame()) {
            mp6::ui::update();
            aurora_end_frame();
            mp6_display_pace_frame(); /* MAILBOX: no frames past the refresh rate */
        } else {
            // Respect the selected presentation mode; do not impose a second
            // 60 Hz UI timer. Still yield while minimized/surface unavailable.
            mp6_host_sleep_ns(1000000ull);
        }
    }

    if (quit) {
        return 1;
    }
    return 0;
}
