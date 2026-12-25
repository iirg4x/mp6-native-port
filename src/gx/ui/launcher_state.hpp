/* Launcher state bridge: the interface between launcher_core.cpp (config,
 * mode decision, settings, disc assets) and the partyboard UI widgets in this
 * directory (docs/PARTYBOARD_PROVENANCE.md), which take getter/setter lambdas
 * over this state. mp6_config.json stays the persistence layer. */
#pragma once

#include <cstddef>
#include "mp6_touch_config.hpp"

enum Mp6WindowMode {
    MP6_WINMODE_WINDOWED = 0,
    MP6_WINMODE_FULLSCREEN = 1, /* SDL3 borderless desktop fullscreen */
};

/* One mutually exclusive AA mode. Optimized Windows builds apply the complete
 * selection between frames. Legacy shared backends latch MSAA/SSAA at startup
 * and allow FXAA only when neither is active. SSAA is desktop-only. */
enum Mp6AaMode {
    MP6_AA_OFF = 0,
    MP6_AA_MSAA4X = 1,
    MP6_AA_FXAA = 2,
    MP6_AA_SSAA15 = 3,
    MP6_AA_SSAA2X = 4,
    /* 5..23: upscalers, MP6_ENH_AA_FSR1_QUALITY..MP6_ENH_AA_FSR_ULTRA_PERFORMANCE
     * (include/mp6_enhancements.h); launcher_core.cpp maps them onto Aurora. */
    MP6_AA_UPSCALER_FIRST = 5,
    MP6_AA_UPSCALER_LAST = 23,
};

struct Mp6LauncherConfig {
    int skipLauncher;       /* launcher.skip */
    int windowMode;         /* video.window_mode */
    float windowScale;      /* video.window_scale: 0 = leave alone; 1/1.5/2/3 = 640x480 * s */
    int vsync;              /* video.vsync -- the BOOT state; applies LIVE when toggled */
    char backend[24];       /* video.backend (next launch) */
    /* video.display: the output the window opens on. "auto" (default) = highest
         * refresh rate; "primary" = OS placement; anything else matches
         * SDL_GetDisplayName case-insensitively, falling back to "auto". The default
         * deliberately changes old behaviour: with vsync a window on a 75 Hz primary
         * can never present faster than 75/s. */
    char display[64];       /* video.display */
    /* video.window_x / video.window_y: the window's last position, in absolute
     * desktop coordinates. -1 means unset, which preserves the previous
     * behaviour exactly. Written once per session at clean shutdown, never per
     * move, and refused at launch when the position no longer lands on any
     * attached output (unplugging a monitor must not hide the window). */
    int windowX;            /* video.window_x */
    int windowY;            /* video.window_y */
    /* Anti-Aliasing (video.aa): the single Mp6AaMode enum above -- the source
     * of truth for all AA. P1's MSAA sample count, P2's live FXAA post pass
     * and P3's SSAA factor are all DERIVED from this one field (see
     * mp6_launcher_cfg_msaa/_post_aa/_ssaa, launcher_core.cpp). Offscreen
     * passes (shadow map, freecam depth-peek) are unaffected -- they render
     * at a fixed sampleCount of their own regardless of this value. */
    int aa;                  /* video.aa (Mp6AaMode) */
    int ambientOcclusion;  /* enhancements.ambient_occlusion: Off/Subtle/Strong; RT AO fallback */
    int bloom;             /* enhancements.bloom: Off/Subtle/Strong, live */
    int cameraEffects;     /* enhancements.camera_effects: Mp6EnhCameraEffects, live */
    int hdr;               /* video.hdr: HDR output where the display has it on, live */
    int showFps;            /* video.show_fps */
    int fpsCorner;          /* video.fps_corner: 0 TL, 1 TR, 2 BL, 3 BR */
    double tickHz;          /* game.tick_hz: 60 default; 0 = free-run */
    char contentRoot[1024]; /* game.content_root: "" = auto */
    int masterVolume;       /* audio.master_volume: 0..100 */
    int musicVolume;        /* audio.music_volume: 0..100, within the master volume */
    int sfxVolume;          /* audio.sfx_volume: 0..100, within the master volume */
    int menuMotion;         /* interface.menu_motion: decorative menu animation */
    int unlockAll;          /* game.unlock_all: the Unlock All mod (include/mp6_mods.h);
                               default off, published live, never written into saves */
    int quickPlay;          /* game.quick_play: the Quick Party mod (include/mp6_mods.h);
                               1 = off (default), 2..4 = board speed, published live */
    int microphone;         /* game.microphone: the GameCube Mic in slot B (include/mp6_mic.h);
                               default on, published live */
    /* video.widescreen, default off (4:3 pillarbox). On: the window resizes
         * freely (ignoring the 4:3 lock) and the render target, camera aspect and
         * HUD follow the live window aspect (aurora_bridge.c, mp6_widescreen.h). */
    int widescreen;         /* video.widescreen */
    /* Shadow Quality (mp6_shadow_quality.h): 1 = native, or 2/4/8/16; anything
         * else loads as 1. The applied scale may be lower if HEAP_MODEL is short;
         * this stores the user's choice, not the clamped result. */
    int shadowQuality;      /* video.shadow_quality */
    /* Unlocked FPS (mp6_unlocked_fps.h): logic stays 60 Hz, extra frames replay
         * the last tick's GX stream with interpolated matrices. Off is an exact
         * no-op. Applies live; MP6_UNLOCKED_FPS wins when set. The retired
         * video.fi_mode key is ignored on load. */
    int unlockedFps;        /* video.unlocked_fps */
    /* video.frame_blending: Unlocked FPS smooth mode, default on (include/mp6_unlocked_fps.h,
     * mp6_fi_smooth_hide_tick) -- in-between frames blend the last two ticks
     * instead of predicting ahead, for one tick of extra delay. LIVE. */
    int smoothFrames;
    /* video.shadow_soft selects soft edges for ray-traced lighting and
     * filtered edges on 4x+ projected shadow maps. Applies during play. */
    int shadowSoft;
    /* The Windows selectors use the existing bool keys to remember each ray
     * tracing choice and keep its raster mode available as a fallback. */
    int rtShadows; /* video.rt_shadows: Lighting set to Ray Traced. */
    int rtGi;      /* video.rt_gi: Global illumination with Ray Traced lighting. */
    int rtPbr;     /* video.rt_pbr: Metallic-roughness materials with GI. */
    int rtAo;      /* video.rt_ao: Ambient Occlusion set to Ray Traced. */
    /* video.per_pixel_lighting: 0 Original (per-vertex, default), 1 Per-pixel.
     * Also used for raster lighting when Lighting is set to Ray Traced. */
    int perPixelLighting;
    /* Texture filtering (aurora_set_texture_filtering), both LIVE and default
     * off. video.anisotropy: 1 = the game's own filtering, 2/4/8/16 =
     * anisotropic filtering on 3D draws. video.texture_upscale: 1 = off,
     * 2..4 = xBR-upscaled copies for textures drawn in 2D. */
    int anisotropy;
    int textureUpscale;
    /* Store the count. GP6E01 uses 32, and 16 remains a supported choice. */
    int sfxVoices;          /* enhancements.sfx_voices: 16 or 32 */
    /* Expanded heaps (enhancements.heap_scale): the multiplier applied to
     * HuMem's capacities over HeapSizeTbl -- 1 is retail, 4 is the raise.
     * UI + config only in this lane; the HuMem-side consumer (and its
     * configured-size audit) land in the memory lane. */
    int heapScale;          /* enhancements.heap_scale: 1 or 4 */
    /* video.gpu_boost_test: dev builds' GPU Boost Test preset (include/mp6_gpu_boost.h),
     * 0 Off (default), 1.. = A.. ; ignored by release builds. Live. */
    int gpuBoost;
    /* video.bloom_chain_test: dev builds' Bloom Chain Test (0 the platform's own
     * chain, 1 RGB10A2 four-tap, 2 RGBA16Float nine-tap); release builds ignore it. */
    int bloomChain;
    Mp6TouchConfig touch;   /* touch.* -- live, host-owned Android overlay */
};

namespace mp6::ui {

/* --- config store (launcher_core.cpp) --- */
Mp6LauncherConfig &cfg();
void cfg_save();            /* persist immediately (their setValue+config::Save() pairing) */

/* --- Enhancements presets (include/mp6_enhancements.h has the contract) ---
 * The settings UI never derives or applies a preset itself: the pure table and
 * the derivation live in src/enh/mp6_enhancements.c (which is what the
 * unit test drives), and these two bridge them to the config store. */
int enh_preset_current();          /* Mp6EnhPreset derived from saved settings */
void enh_preset_apply(int preset); /* write the tier into cfg(); caller saves/applies */

/* --- restart-pending (backend/vsync captured at launch) --- */
bool restart_pending();

/* --- settings application (live) --- */
void apply_display();       /* window mode/size/aspect (validates env levers) */
void apply_volume();        /* SDL stream master gain */

/* --- content root --- */
bool content_ready();       /* configured-or-auto root currently valid (cached) */
void refresh_content_state();
bool content_missing_movies(); /* linked content predates the movie/ import */

/* --- misc display strings --- */
const char *port_version(); /* "VERSION (VERSION_CODE, commit)" */
const char *save_dir_abs(); /* absolute save folder path (display / open) */

/* --- run-loop flags (prelaunch buttons -> mp6_launcher_run_menu loop) --- */
void request_play();
void request_quit();
bool play_requested();
bool quit_requested();

/* --- disc-decoded branding (RmlUi runtime-texture provider "mp6tex") --- */
bool wordmark_available();  /* provider serves mp6tex://wordmark */

/* --- resource resolution ([MP6]: res/ next to cwd, else next to exe) --- */
const char *resource_base();                 /* absolute res/ dir, forward slashes */
/* Replaces every `"res/` in a ripped RML source string with the resolved
 * absolute base -- keeps the ripped document sources byte-close to
 * partyboard's originals while loading from our layout. */
void format_document_source(const char *raw, char *out, size_t n);

} // namespace mp6::ui
