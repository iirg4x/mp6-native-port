/* Process entry point. game/main.c's main() is compiled as GameMain()
 * (-Dmain=GameMain for that file only) and runs the original boot unmodified;
 * the port's differences live behind the src/ layer. GameMain() never returns;
 * the process exits through the tick budget, the window closing, or OSPanic.
 *
 * Two build shapes: --headless links no Aurora at all (the null shims count
 * ticks), because a linked but idle Aurora would keep filling its GX FIFO with
 * nothing draining it. The windowed build calls aurora_initialize() before
 * GameMain reaches GXInit; <aurora/main.h> renames this main to aurora_main,
 * which Aurora's own entry point calls. */
#include "mp6_boot.h"
#include "mp6_disc_art.h"
#include "mp6_diag.h"
#include "mp6_widescreen.h" /* mp6_widescreen_set_enabled */
#include "mp6_enhancements.h" /* mp6_enh_widescreen -- the switch's one front door */
#include "mp6_aa_resolve.h"
#include "host.h" /* mp6_host_crash_install, mp6_host_image_below_4gb */
#include "mp6_path.h"
#include "mp6_parse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h> /* strcmp -- the --input-script arg scan in BOTH mains */

extern void GameMain(void); /* game/main.c's `main`, renamed via -Dmain=GameMain */

void mp6_arena_init(void);

/* Fail at boot unless the executable image is entirely below 4 GB: code
 * addresses are truncated to u32 in jmp_buf.lr and module prolog/epilog
 * fields. The image is linked at 0x10000000 with ASLR off, so this guards
 * against a link change. Silent on success to keep boot logs stable. */
static void mp6_prepare_low_memory(void)
{
    if (!mp6_host_image_below_4gb()) {
        fprintf(stderr,
                "[FATAL] mp6 boot: the game image (code + static data) is NOT proven entirely below "
                "4GB -- the u32<->pointer model requires it (code addresses live in jmp_buf.lr and "
                "OSModuleHeader prolog/epilog; game/memory.c BLOCK_CHECK tests the high bit). Verify "
                "tools/build.py still links with --image-base=0x10000000 and --no-dynamicbase "
                "(ASLR off).\n");
        fflush(stderr);
        exit(1);
    }
#ifdef _WIN32
    if (!mp6_host_memory_prepare()) {
        fprintf(stderr, "[FATAL] mp6 boot: could not reserve low-address game memory before graphics startup\n");
        fflush(stderr);
        exit(1);
    }
#endif
}

#ifdef MP6_HEADLESS_BUILD

/* The headless boot body: Windows' main() calls it; on Android the launcher
 * dlsyms it from libmp6game.so (which has no main). ticks <= 0 keeps the
 * 60-tick default. */
int mp6_headless_main(int ticks)
{
    /* Line-buffer stdout so a line printed just before a hang or kill (game/
         * process.c's stack-overlap printf before its while(1)) isn't lost. */
    setvbuf(stdout, NULL, _IOLBF, 4096);
    mp6_host_crash_install();
    mp6_prepare_low_memory(); /* claim game address space before host allocations */

    if (!mp6_dvd_load_art()) return 2;
    if (ticks > 0) mp6_max_ticks = ticks;
    mp6_enh_cache_environment();

    printf("[BOOT] mp6native starting (--headless: null platform, no Aurora) -- tick budget %d\n", mp6_max_ticks);
    fflush(stdout);

    mp6_os_globals_init();
    mp6_arena_init();

    printf("[BOOT] calling GameMain() (game/main.c's main(), renamed)\n");
    fflush(stdout);

    GameMain();

    /* Unreachable in practice -- GameMain() is an infinite loop on real
     * hardware too. Fall through defensively rather than relying on that. */
    printf("[BOOT] GameMain() returned unexpectedly -- exiting 0\n");
    return 0;
}

#ifndef __ANDROID__
int main(int argc, char **argv)
{
    int ticks = 0;
    int i;
    /* Accept --input-script and the numeric budget in either order, as the
         * windowed main does. Unknown args are ignored; a malformed number is fatal. */
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--input-script") == 0 && i + 1 < argc) {
            mp6_input_script_init(argv[i + 1]);
            i++; /* consume the spec argument too */
        } else if (!mp6_parse_i32_strict(argv[i], 1, INT_MAX, &ticks)) {
            /* Unchanged strictness: any arg that is not the script flag
             * still has to be a valid tick budget or the run is refused. */
            fprintf(stderr, "[BOOT] invalid headless tick budget '%s' (expected 1..%d)\n",
                    argv[i], INT_MAX);
            return 2;
        }
    }
    return mp6_headless_main(ticks);
}
#endif /* !__ANDROID__ -- the Android .so has no main; see mp6_headless_main */

#else /* !MP6_HEADLESS_BUILD -- real Aurora window/GX build */

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/main.h> /* #define main aurora_main -- see file header comment */
#ifdef _WIN32
#include <SDL3/SDL_hints.h> /* SDL_HINT_WINDOWS_INTRESOURCE_ICON */
#include "mp6_raytracing.h"
#endif

#include <string.h> /* memset, strcmp */

#include "mp6_display.h" /* launch-output selection, the boot present-mode scrape,
                          * and the live present-sync seam (aurora_bridge.c) */

/* Pre-boot launcher (src/gx/ui/launcher_core.cpp, RmlUi adapted from
 * partyboard, docs/PARTYBOARD_PROVENANCE.md). Automation mode (tick budget,
 * --input-script, MP6_AUTO_START_TICKS, MP6_LAUNCHER=0, Android's
 * straight_boot extra) never reads the config. A launcher.skip boot still
 * opens the menu, on Select Game, when no game content is present. */
extern int mp6_launcher_decide_mode(int hasNumericArg, int hasInputScript, int *outShowMenu);
extern int mp6_launcher_cfg_backend(void);
extern int mp6_launcher_cfg_vsync(void);
extern void mp6_launcher_apply_lighting(void); /* Apply GX lighting and the launch override. */
/* The three Anti-Aliasing accessors are PROJECTIONS of mp6_enh_aa_mode() (the
 * enhancements seam), not reads of the config -- see their definitions in
 * launcher_core.cpp. Safe to call on every boot path, automation included:
 * unpublished means retail means AA off. */
extern int mp6_launcher_cfg_msaa(void); /* Anti-Aliasing (MSAA): aurora_initialize-time, restart-pending like backend/vsync */
extern int mp6_launcher_cfg_post_aa(void); /* Anti-Aliasing P2 (FXAA): AuroraPostAA value, applied LIVE (not restart-pending) */
extern float mp6_launcher_cfg_ssaa(void);  /* Anti-Aliasing P3 (SSAA): AuroraConfig.ssaa factor, aurora_initialize-time, restart-pending (desktop-only) */
extern void mp6_launcher_note_session_aa(int msaa, float ssaa, int postAa); /* Anti-Aliasing: what aurora ACTUALLY got this session (config + env levers resolved) */
extern void mp6_launcher_apply_upscaler(int aa); /* Upscalers: the AA mode's DLSS/XeSS/FSR choice, applied from the next frame */
extern void mp6_launcher_apply_texture_filtering(void); /* anisotropic filtering + 2D xBR, live */
extern int mp6_launcher_cfg_window(int *fullscreen, unsigned *width, unsigned *height);
extern void mp6_launcher_apply_display_settings(void *sdlWindow);
extern int mp6_launcher_run_menu(void *sdlWindow);
extern void mp6_launcher_apply_game_settings(void);
extern int mp6_launcher_content_ready(void);


/* Aurora's pipeline cache owns compilation and progress rendering.
 * Declared here because aurora/gfx.h's C half needs <stdbool.h>. */
extern int aurora_pipeline_warmup_needed(void);
extern void aurora_pipeline_warmup_material_target(int enabled);
extern void aurora_pipeline_warmup_begin(int background, const uint32_t *firstScenes, uint32_t firstSceneCount);
extern int aurora_pipeline_warmup_poll(uint32_t *done, uint32_t *total);
extern void aurora_pipeline_warmup_draw(uint32_t done, uint32_t total);
extern void mp6_ao_register_pipeline_type(void); /* AO pipelines are in the build */
extern uint32_t mp6_shader_warmup_scene_order(const uint32_t **scenes); /* dll_bridge.c */

enum Mp6ShaderWarmup {
    MP6_WARMUP_SKIP,
    MP6_WARMUP_BEFORE_MENU,
    MP6_WARMUP_BEFORE_PLAY,
    MP6_WARMUP_BACKGROUND
};

static enum Mp6ShaderWarmup mp6_shader_warmup_mode(int launcherMode)
{
    if (!launcherMode) return MP6_WARMUP_SKIP;
#if defined(__EMSCRIPTEN__)
    return MP6_WARMUP_BEFORE_MENU; /* No native compilation threads. */
#elif defined(__ANDROID__) || defined(_WIN32)
    /* Let the player choose files and set up controls while shaders build.
     * Finish before the first game tick to keep that work out of gameplay. */
    return MP6_WARMUP_BEFORE_PLAY;
#else
    return MP6_WARMUP_BACKGROUND;
#endif
}

static enum Mp6ShaderWarmup mp6_begin_shader_warmup(int launcherMode)
{
    const enum Mp6ShaderWarmup mode = mp6_shader_warmup_mode(launcherMode);
    const uint32_t *scenes = NULL;
    uint32_t sceneCount;
    if (mode == MP6_WARMUP_SKIP) return mode;
    mp6_ao_register_pipeline_type();
#if defined(_WIN32) && !defined(__ANDROID__)
    aurora_pipeline_warmup_material_target(mp6_rt_shadows_enabled() && aurora_rt_shadows_supported());
#endif
    if (!aurora_pipeline_warmup_needed()) return MP6_WARMUP_SKIP;
    sceneCount = mp6_shader_warmup_scene_order(&scenes);
    aurora_pipeline_warmup_begin(mode != MP6_WARMUP_BEFORE_MENU, scenes, sceneCount);
    return mode;
}

/* Both blocking paths use the same event loop. A warm cache or a build that
 * finished during import needs no progress frame. Return 1 on window close. */
static int mp6_wait_for_shaders(void)
{
    uint32_t done = 0, total = 0;
    while (aurora_pipeline_warmup_poll(&done, &total)) {
        const AuroraEvent *event = aurora_update();
        while (event != NULL && event->type != AURORA_NONE) {
            if (event->type == AURORA_EXIT) return 1;
            ++event;
        }
        if (aurora_begin_frame()) {
            aurora_pipeline_warmup_draw(done, total);
            aurora_end_frame();
        }
        /* Leave the cores to the compile threads (presents may be unsynced). */
        mp6_host_sleep_ns(4000000ull);
    }
    return 0;
}

static int mp6_run_prelaunch(void *window, int showMenu, enum Mp6ShaderWarmup warmup)
{
    /* Even a skipped menu must finish pending compilation before the first tick. */
    if (showMenu && mp6_launcher_run_menu(window)) return 1;
    if (warmup == MP6_WARMUP_BEFORE_PLAY && mp6_wait_for_shaders()) return 1;
#if defined(_WIN32) && !defined(__ANDROID__)
    /* Picture can change the target layout while the first batch is running.
     * Only queue again if the final settings need a different set. */
    if (showMenu && warmup != MP6_WARMUP_BACKGROUND &&
        mp6_begin_shader_warmup(1) == MP6_WARMUP_BEFORE_PLAY && mp6_wait_for_shaders()) return 1;
#endif
    return 0;
}

int main(int argc, char **argv) /* expands to aurora_main via aurora/main.h */
{
    mp6_prepare_low_memory(); /* claim game address space before graphics/launcher */

    int launcherMode; /* see mp6_launcher_decide_mode's truth table */
    int showMenu = 0;
    launcherMode = mp6_launcher_decide_mode(0, 0, &showMenu);
    /* Android's MP6_*= argument import has already completed before this
     * shared entry point. Later settings publications refresh the cache. */
    mp6_enh_cache_environment();


    /* Zero-initialized: Aurora's MEM1/ARAM emulation stays off, since the game
         * arena (src/os/arena.c) serves every allocation. */
    AuroraConfig config;
    int bootFxaaOn = 0;
    memset(&config, 0, sizeof(config));
    /* Test-isolation protocol: the title includes this checkout's own
     * workspace directory name so a title-based window lookup from
     * automated test tooling can never accidentally grab a DIFFERENT
     * mp6-native checkout's window if more than one is running at once. */
    config.appName = "mp6native [mp6-native]";
    /* Leave legacy cached shader configurations behind without deleting them.
     * A stale Last Five Turns configuration can crash startup precompilation.
     * Only graphics caches change location; saves/settings keep their paths. */
    char *gpuCachePath = mp6_bridge_gpu_cache_path(config.appName, getenv("MP6_GPU_CACHE_PATH"));
    if (gpuCachePath == NULL) {
        fprintf(stderr, "[BOOT] failed to prepare graphics cache\n");
        return 2;
    }
    config.cachePath = gpuCachePath;
    config.desiredBackend = BACKEND_AUTO;
    config.vsync = true;
    /* Resolve the backend and initial VSync before starting Aurora. */
    const char *vsyncEnv = getenv("MP6_VSYNC");
    if (launcherMode) {
        /* Create the window in its saved mode and size: switching once it is
         * on screen showed the windowed frame first. MP6_WINDOW_SIZE wins. */
        int fullscreen = 0;
        unsigned w = config.windowWidth, h = config.windowHeight;
        if (mp6_launcher_cfg_window(&fullscreen, &w, &h)) {
            config.startFullscreen = fullscreen != 0;
            if (config.windowWidth == 0) {
                config.windowWidth = w;
                config.windowHeight = h;
            }
        }
        config.desiredBackend = (AuroraBackend)mp6_launcher_cfg_backend();
        config.vsync = mp6_launcher_cfg_vsync() ? true : false;
#ifdef __EMSCRIPTEN__
        /* The web can't tear (a canvas reaches the screen once per refresh), so
                 * vsync off only drew frames the browser discarded. Always on. */
        config.vsync = true;
#endif
#ifdef __ANDROID__
        /* Android composites every surface and FIFO only hurt pacing (S22+ at
                 * 120 Hz: 42% of refreshes without a new frame vs 18% with MAILBOX).
                 * Always MAILBOX; the row is hidden. */
        config.vsync = false;
#endif
    } else {
        /* Automation defaults vsync off so scripted drives run as fast as the
                 * machine allows (with the throttle also off). Real-time gates set
                 * MP6_TICK_HZ=60; MP6_VSYNC=1 turns vsync back on. */
        config.vsync = vsyncEnv != NULL && vsyncEnv[0] == '1';
    }
#if !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
    /* An explicit desktop benchmark override also applies with the launcher
     * enabled, so the run can use the user's other saved settings. */
    if (vsyncEnv != NULL && (vsyncEnv[0] == '0' || vsyncEnv[0] == '1') && vsyncEnv[1] == '\0') {
        config.vsync = vsyncEnv[0] == '1';
    }
#endif
    /* Resolve the one Anti-Aliasing setting before Aurora starts; MSAA, SSAA and
         * post AA are projections of it. Any AA env lever overrides video.aa, with
         * MP6_MSAA=4 > MP6_SSAA=1.5|2 > MP6_FXAA=1 among enabled requests, and Off
         * when none is enabled. SSAA is desktop-only. The cfg values come from the
         * enhancements seam, which is retail in automation. */
    {
        const char *ms = getenv("MP6_MSAA");
        const char *ss = getenv("MP6_SSAA");
        const char *fx = getenv("MP6_FXAA");
        int cfgMsaa;
        float cfgSsaa = 1.0f;
        int cfgFxaa;
        Mp6AaResolved aa;

        cfgMsaa = mp6_launcher_cfg_msaa();
#ifndef __ANDROID__
        cfgSsaa = mp6_launcher_cfg_ssaa();
#endif
        cfgFxaa = mp6_launcher_cfg_post_aa();
        aa = mp6_aa_resolve(ms, ss, fx, cfgMsaa, cfgSsaa, cfgFxaa,
#ifndef __ANDROID__
                            1
#else
                            0
#endif
                            );
        config.msaa = aa.msaa;
#ifndef __ANDROID__
        config.ssaa = aa.ssaa;
#endif
        bootFxaaOn = aa.fxaa;
    }
#ifdef __ANDROID__
    /* Android: launcher resources are APK assets opened by relative path; an
         * empty resourcesPath keeps Aurora from prefixing "./", which the asset
         * manager doesn't normalize. */
    config.resourcesPath = "";
#endif
    config.logLevel = LOG_ERROR;
    /* Negative = OS-default placement. Aurora treats any non-negative value as
         * exact, and 0,0 puts the caption off-screen. */
    config.windowPosX = -1;
    config.windowPosY = -1;
    /* Launch output (video.display / window_x / window_y, MP6_WINDOW_DISPLAY):
         * with present sync on, the output's refresh rate caps presents, and the OS
         * default is the primary display. Resolved after MP6_WINDOW_SIZE (it centres
         * the final size) and before aurora_initialize (which shows the window).
         * Automation keeps the default. */
#ifdef _WIN32
    /* Window/taskbar icon = the exe's embedded app icon (packaging/windows/
     * mp6.rc). Read when SDL registers its window class, so it must be set
     * before the first SDL video init, which the resolver below may do. */
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "101");
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "101");
#endif
    {
        int posX = -1, posY = -1;
        if (mp6_display_resolve_launch_pos(launcherMode, config.windowWidth,
                                           config.windowHeight, &posX, &posY)) {
            config.windowPosX = posX;
            config.windowPosY = posY;
        }
    }

    AuroraInfo info = aurora_initialize(argc, argv, &config);
    free(gpuCachePath); /* Aurora duplicates config.cachePath during initialization. */
    const AuroraSurfaceInfo surface = aurora_get_surface_info();
    if (surface.maxTextureDimension2D > 0 && surface.maxTextureDimension2D <= 1000000u) {
        mp6_aurora_record_max_texture_dimension_2d((int)surface.maxTextureDimension2D);
    }
#if defined(MP6_REPORT_SHADER_SEED) || defined(__EMSCRIPTEN__)
    {
        /* The bundled shader seed (res/initial_pipeline_cache.db) must load on
         * every platform, offline too; a missing one means first visits compile
         * shaders mid-game. One line either way (the web page reports it).
         * Declared here: aurora/gfx.h's C half needs <stdbool.h>. */
        extern int aurora_pipeline_seed_ok(void);
        extern const char *aurora_pipeline_seed_status(void);
        fprintf(stderr, "[MP6-PIPE] seed %s: %s\n", aurora_pipeline_seed_ok() ? "ok" : "MISSING",
                aurora_pipeline_seed_status());
        fflush(stderr);
    }
#endif
    /* Apply the single AA decision's live post-process projection after Aurora
     * starts. The init-time projections above are guaranteed to be native when
     * bootFxaaOn is true, so FXAA can never stack with MSAA or SSAA. Report the
     * effective trio to the launcher for its live/restart-pending bookkeeping. */
    {
        aurora_set_post_aa(bootFxaaOn ? AURORA_POST_AA_FXAA : AURORA_POST_AA_NONE);
    }
    mp6_launcher_apply_lighting();
    {
        mp6_launcher_apply_upscaler(mp6_enh_aa_mode());
        /* Motion blur's motion vectors are set every frame (scene_post.cpp);
         * set them now too, so the first-launch shader build and the first
         * scenes prewarm the motion vector pipelines. */
        aurora_set_motion_vectors(mp6_enh_motion_blur());
        mp6_launcher_apply_texture_filtering();
        mp6_launcher_note_session_aa((int)config.msaa,
#ifndef __ANDROID__
                                     config.ssaa,
#else
                                     1.0f,
#endif
                                     bootFxaaOn);
    }
    /* Window placement and the 4:3 resize constraint, before the first frame. */
    mp6_bridge_window_policy_init((void *)info.window);
    /* Seed the live vsync state and the output-crossing latch, and register
         * `vsync`. After window_policy_init, which stashes the window handle. */
    mp6_display_init(config.vsync ? 1 : 0);
    /* Move the window to the chosen output (Aurora drops negative coordinates). */
    mp6_display_apply_launch_pos();
    /* Move a self-owned debug console clear of the game window now that
     * it exists -- see mp6_boot.h and src/gx/aurora_bridge.c. AFTER the
     * placement above so it is measured against the window's final position. */
    mp6_bridge_post_window_init((void *)info.window);

    /* Queue once. Each platform chooses when the player must wait. */
    const enum Mp6ShaderWarmup warmup = mp6_begin_shader_warmup(launcherMode);
    if (warmup == MP6_WARMUP_BEFORE_MENU && mp6_wait_for_shaders()) {
        aurora_shutdown();
        return 0;
    }

    /* The launcher menu, interactive launches only. Runs the exact
     * aurora frame cycle the game itself uses, BEFORE any game state
     * exists; Play falls through to the unchanged boot below, Quit exits
     * cleanly. In automation mode (every harness invocation) launcherMode
     * is false and this whole block is two untaken branches. */
    if (launcherMode) {
        /* Window mode and size from config, also on launcher.skip boots. */
        mp6_launcher_apply_display_settings((void *)info.window);
        /* launcher.skip with no game content: open the menu on Select Game rather
                 * than boot into a missing-FST black screen. */
        if (!showMenu && !mp6_launcher_content_ready()) {
            showMenu = 1;
        }
        if (mp6_run_prelaunch((void *)info.window, showMenu, warmup)) {
            { /* UI documents down BEFORE the RmlUi context dies -- else the
               * CRT destroys them post-shutdown, an observed teardown UAF
               * (mp6_launcher_ui_teardown's comment, launcher_core.cpp). */
                extern void mp6_launcher_ui_teardown(void);
                mp6_launcher_ui_teardown();
            }
            aurora_shutdown();
            return 0;
        }
        /* Menu-or-not, apply the boot-time settings (tick rate, content
         * root, volume) so `launcher.skip` boots honor the config too. */
        mp6_launcher_apply_game_settings();
#ifdef _WIN32
        mp6_rt_prepare_pipelines();
#endif
    }

    if (!mp6_dvd_load_art()) {
        /* The drive can disappear between the last content check and Play. */
        fprintf(stderr, "Game graphics unavailable. Link your USA disc again.\n");
        if (launcherMode) {
            extern void mp6_launcher_ui_teardown(void);
            mp6_launcher_ui_teardown();
        }
        aurora_shutdown();
        return 2;
    }

    /* Decide widescreen once, before GameMain, from the enhancements seam
         * (MP6_ENH_WIDESCREEN, preset, config, retail; automation stays off). Must
         * precede the content-aspect policy below, which reads it. */
    mp6_widescreen_set_enabled(mp6_enh_widescreen());

    /* Fit the game's content to the window, right before GameMain on every boot
         * path, after the launcher has drawn against the real window. */
    mp6_bridge_apply_content_aspect_policy(1); /* 4:3 unless widescreen or MP6_FREE_ASPECT */

    mp6_os_globals_init();
    mp6_arena_init();


    GameMain();

    /* GameMain() doesn't return (VIWaitForRetrace exits the process); shut down
         * defensively if it ever does. */
    { extern void mp6_launcher_ui_teardown(void); mp6_launcher_ui_teardown(); }
    aurora_shutdown();
    return 0;
}

#ifdef __ANDROID__
/* Android windowed entry: Mp6Activity names libmp6game.so and
 * mp6_android_main, and SDL runs this on its thread.
 *   1. Arguments shaped MP6_NAME=VALUE become environment variables (am start
 *      --es args "MP6_AUTO_START_TICKS=200,320"); the rest go to aurora_main.
 *   2. MP6_HOST_BASE is the external files dir when it (or the internal one)
 *      holds GP6E01/sys/fst.bin, else external, so the missing-disc message
 *      names the folder to fill.
 * The SDL storage getters are declared by hand to keep the include set. */
#include <sys/stat.h> /* mkdir */

extern const char *SDL_GetAndroidExternalStoragePath(void);
extern const char *SDL_GetAndroidInternalStoragePath(void);
extern int mp6_import_recover_disc_root(const char *destDiscRoot);
extern int mp6_dvd_validate_disc_root(const char *discRoot, char *err, size_t errn);

static int mp6_android_has_fst(const char *base)
{
    char root[1200];
    char err[256];
    if (mp6_path_join_checked(root, sizeof(root), base, "GP6E01") != 0) return 0;
    mp6_import_recover_disc_root(root);
    return mp6_dvd_validate_disc_root(root, err, sizeof(err));
}

int mp6_android_main(int argc, char **argv)
{
    static char *fwdArgv[33];
    static char baseDir[1200];
    int fwdArgc = 0;

    /* Trap BACK so it can't finish the activity mid-save; it reaches the game as
         * SDL_SCANCODE_AC_BACK (B). An explicit override still wins. */
    setenv("SDL_ANDROID_TRAP_BACK_BUTTON", "1", 0);

    /* (1) MP6_*=... app arguments -> env; the rest forwards. */
    fwdArgv[fwdArgc++] = (argc > 0 && argv && argv[0]) ? argv[0] : (char *)"mp6native";
    fwdArgv[fwdArgc] = NULL;

    /* (2) base dir -> MP6_HOST_BASE (host_android.c resolves disc/save/pref
     * under it; a caller-exported value still wins, same as the launcher). */
    {
        const char *ext = SDL_GetAndroidExternalStoragePath();
        const char *inl = SDL_GetAndroidInternalStoragePath();
        char extBase[1200] = {0};
        char inlBase[1200] = {0};
        int extOk = ext && ext[0] &&
                    mp6_path_join_checked(extBase, sizeof(extBase), ext, "mp6") == 0;
        int inlOk = inl && inl[0] &&
                    mp6_path_join_checked(inlBase, sizeof(inlBase), inl, "mp6") == 0;
        if (extOk && mp6_android_has_fst(extBase)) {
            mp6_path_copy_checked(baseDir, sizeof(baseDir), extBase);
        } else if (inlOk && mp6_android_has_fst(inlBase)) {
            mp6_path_copy_checked(baseDir, sizeof(baseDir), inlBase);
        } else {
            mp6_path_copy_checked(baseDir, sizeof(baseDir),
                                  extOk ? extBase : (inlOk ? inlBase : "/sdcard/mp6"));
        }
        mkdir(baseDir, 0755); /* EEXIST fine -- pref/save writers expect it */
        setenv("MP6_HOST_BASE", baseDir, 0);
    }

    return aurora_main(fwdArgc, fwdArgv); /* the same windowed boot every platform runs */
}
#endif /* __ANDROID__ */

#endif /* MP6_HEADLESS_BUILD */
