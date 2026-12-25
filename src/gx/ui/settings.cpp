/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// The chapter catalog and its apply/save callbacks. Window lifecycle and
// conversion to the native book are in settings_window.cpp.

#include "settings.hpp"
#include "mp6_perf.h" /* Record Diagnostic */
#include "mp6_frame_thread.h" /* Frame Thread */
#include <chrono>
#include <filesystem>

#include "bool_button.hpp"
#include "content_setup.hpp"  /* [MP6] A4: guided content import dialog */
#include "launcher_state.hpp" /* [MP6] our config bridge */
#include "number_button.hpp"
#include "modal.hpp"
#include "pane.hpp"
#include "ui.hpp"
#include <SDL3/SDL_gamepad.h>

#include <SDL3/SDL_misc.h> /* [MP6] SDL_OpenURL for the save-folder action */
#include <SDL3/SDL_filesystem.h> /* [MP6] SDL_GetPathInfo for savestate slot stat */
#include <SDL3/SDL_time.h>       /* [MP6] SDL_TimeToDateTime for slot timestamps */
#include <SDL3/SDL_stdinc.h>     /* [MP6] SDL_strcasecmp / SDL_free for the Display row */
#include <SDL3/SDL_video.h>      /* [MP6] the Display row enumerates the live output set */

#include <algorithm>
#include <array>
#include <aurora/aurora.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <span>

#include "mp6_display.h"   /* [MP6] Video tab: the live VSync apply + the Display row */
#include "mp6_console.h"
#include "mp6_enhancements.h" /* [MP6] Enhancements tab: preset table + derivation */
#include "mp6_freecam.h"   /* [MP6] Mods tab: freecam toggle (include) */
#include "mp6_savestate.h" /* [MP6] Save States tab: slot request/probe seam */
#include "mp6_shadow_quality.h"
#include "mp6_mods.h"
#include "mp6_mic.h"
#include "mp6_gpu_boost.h" /* [MP6] Picture tab: the dev builds' GPU Boost Test row */
#if defined(__ANDROID__) || defined(MP6_SETTINGS_TOUCH_QA)
#include "mp6_touch_pad.h"
#endif

/* [MP6] Mods tab, live Widescreen flip (aurora_bridge.c; see the Mods tab
 * builder below for the honest live-vs-scene-load semantics). */
extern "C" void mp6_widescreen_set_enabled(int enabled);
extern "C" void mp6_bridge_apply_content_aspect_policy(int aspectLockedCfg);

/* 1 = apply legacy FXAA now; 0 = queued full AA transaction or an unsupported
 * legacy transition. See launcher_core.cpp. */
extern "C" int mp6_launcher_aa_apply_live(int aa);
extern "C" void mp6_launcher_apply_texture_filtering(void);

/* SAVESTATE CARVE-OUT: host-owned statics (RmlUi document
 * sources, UI framework state, debug-tool latches) must not be captured or
 * restored. Must sit AFTER this TU's own includes and at preprocessor TOP
 * LEVEL (build.py rejects a conditionally-nested include -- a platform
 * branch would silently uncarve the TU). See mp6_host_section.h. */
#include "mp6_host_section.h"


namespace mp6::ui {

static const char *camera_effects_label(int value)
{
    switch (value) {
    case MP6_ENH_CAMERA_DEPTH_OF_FIELD: return "Depth of Field";
    case MP6_ENH_CAMERA_MOTION_BLUR: return "Motion Blur";
    case MP6_ENH_CAMERA_BOTH: return "Both";
    default: return "Off";
    }
}

static void select_display(const char *name)
{
    if (!mp6_display_select(name)) {
        push_toast({ .type = "display", .title = "Display unavailable",
            .content = "The window could not move to that display. The selection was not saved.",
            .duration = std::chrono::seconds(4) });
        return;
    }
    snprintf(cfg().display, sizeof(cfg().display), "%s", name);
    cfg_save();
}

namespace {


    /* [MP6] our window-size presets (video.window_scale; 0 keeps the
     * current size). 640x480 is HU_FB x1. */
    struct WindowSizePreset {
        float scale;
        const char *label;
    };
    constexpr std::array<WindowSizePreset, 5> kWindowSizePresets = { {
        { 0.0f, "Auto (keep current)" },
        { 1.0f, "640 \xC3\x97 480" },
        { 1.5f, "960 \xC3\x97 720" },
        { 2.0f, "1280 \xC3\x97 960" },
        { 3.0f, "1920 \xC3\x97 1440" },
    } };

    /* One selection chooses a mutually exclusive AA mechanism. */
    struct AaPreset {
        int mode; /* Mp6AaMode */
        const char *label;
    };
    /* SSAA 1.5x/2x are DESKTOP-ONLY (P3): the two rows are gated out of the
     * array itself on Android and touch-QA builds, so both the label lookup
     * and the button loop below exclude them with no per-site guards --
     * mirroring launcher_core.cpp's platform UI gating. */
#if !defined(__ANDROID__) && !defined(MP6_SETTINGS_TOUCH_QA)
    constexpr std::array<AaPreset, 5> kAaPresets = { {
        { MP6_AA_OFF, "Off" },
        { MP6_AA_MSAA4X, "Sharp (MSAA 4x)" },
        { MP6_AA_FXAA, "Fast (FXAA)" },
        { MP6_AA_SSAA15, "Ultra (SSAA 1.5x)" },
        { MP6_AA_SSAA2X, "Ultra (SSAA 2x)" },
    } };
#else
    constexpr std::array<AaPreset, 3> kAaPresets = { {
        { MP6_AA_OFF, "Off" },
        { MP6_AA_MSAA4X, "Sharp (MSAA 4x)" },
        { MP6_AA_FXAA, "Fast (FXAA)" },
    } };
#endif

    /* Upscalers share the selector. FSR 1 runs everywhere; DLSS, XeSS and
     * FSR 3.1+ appear only when this PC's graphics card and driver can run
     * them (aurora_upscalers_supported). */
    struct UpscalerOption {
        int mode; /* Mp6AaMode */
        AuroraUpscaler kind;
        const char *quality; /* appended to the upscaler's name */
        const char *shortQuality;
    };
    constexpr std::array<UpscalerOption, 19> kUpscalerOptions = { {
        { MP6_ENH_AA_FSR1_QUALITY, AURORA_UPSCALER_FSR1, "Quality", "Quality" },
        { MP6_ENH_AA_FSR1_BALANCED, AURORA_UPSCALER_FSR1, "Balanced", "Balanced" },
        { MP6_ENH_AA_FSR1_PERFORMANCE, AURORA_UPSCALER_FSR1, "Performance", "Perf." },
        { MP6_ENH_AA_DLAA, AURORA_UPSCALER_DLSS, nullptr, nullptr },
        { MP6_ENH_AA_DLSS_QUALITY, AURORA_UPSCALER_DLSS, "Quality", "Quality" },
        { MP6_ENH_AA_DLSS_BALANCED, AURORA_UPSCALER_DLSS, "Balanced", "Balanced" },
        { MP6_ENH_AA_DLSS_PERFORMANCE, AURORA_UPSCALER_DLSS, "Performance", "Perf." },
        { MP6_ENH_AA_DLSS_ULTRA_PERFORMANCE, AURORA_UPSCALER_DLSS, "Ultra Performance", "Ultra Perf." },
        { MP6_ENH_AA_XESS_NATIVE, AURORA_UPSCALER_XESS, "Native AA", "Native AA" },
        { MP6_ENH_AA_XESS_ULTRA_QUALITY, AURORA_UPSCALER_XESS, "Ultra Quality", "Ultra Quality" },
        { MP6_ENH_AA_XESS_QUALITY, AURORA_UPSCALER_XESS, "Quality", "Quality" },
        { MP6_ENH_AA_XESS_BALANCED, AURORA_UPSCALER_XESS, "Balanced", "Balanced" },
        { MP6_ENH_AA_XESS_PERFORMANCE, AURORA_UPSCALER_XESS, "Performance", "Perf." },
        { MP6_ENH_AA_XESS_ULTRA_PERFORMANCE, AURORA_UPSCALER_XESS, "Ultra Performance", "Ultra Perf." },
        { MP6_ENH_AA_FSR_NATIVE, AURORA_UPSCALER_FSR, "Native AA", "Native AA" },
        { MP6_ENH_AA_FSR_QUALITY, AURORA_UPSCALER_FSR, "Quality", "Quality" },
        { MP6_ENH_AA_FSR_BALANCED, AURORA_UPSCALER_FSR, "Balanced", "Balanced" },
        { MP6_ENH_AA_FSR_PERFORMANCE, AURORA_UPSCALER_FSR, "Performance", "Perf." },
        { MP6_ENH_AA_FSR_ULTRA_PERFORMANCE, AURORA_UPSCALER_FSR, "Ultra Performance", "Ultra Perf." },
    } };

    /* "DLSS", "XeSS", "FSR 1", and "FSR 4" or "FSR 3" for the temporal FSR,
     * from the version the AMD runtime picked for this card. */
    std::string upscaler_family(AuroraUpscaler kind)
    {
        switch (kind) {
        case AURORA_UPSCALER_FSR1: return "FSR 1";
        case AURORA_UPSCALER_DLSS: return "DLSS";
        case AURORA_UPSCALER_XESS: return "XeSS";
        case AURORA_UPSCALER_FSR: {
            const char *name = aurora_upscaler_name(AURORA_UPSCALER_FSR);
            if (name && std::strncmp(name, "FSR ", 4) == 0 && name[4] >= '1' && name[4] <= '9') {
                return std::string("FSR ") + name[4];
            }
            return "FSR";
        }
        default: return "";
        }
    }

    std::string upscaler_label(const UpscalerOption &o, bool shortForm)
    {
        if (o.mode == MP6_ENH_AA_DLAA) return "DLAA";
        return upscaler_family(o.kind) + " " + (shortForm ? o.shortQuality : o.quality);
    }

    bool upscaler_available(AuroraUpscaler kind)
    {
        return (aurora_upscalers_supported() & (1u << kind)) != 0;
    }

    /* ------------------------------------------------------------------
     * ENHANCEMENTS ([MP6], ours -- not partyboard's).
     *
     * The port ships enhanced by default and every enhancement has a
     * faithful-off switch. The six switches live in ONE named group with a
     * preset selector on top; the preset table and the label derivation are
     * NOT here -- they are pure C in src/enh/mp6_enhancements.c (which
     * is what tools/enh_preset_selftest.c drives), reached through
     * launcher_state.hpp's enh_preset_current()/enh_preset_apply(). This
     * file only renders them and applies the live side effects.
     * ------------------------------------------------------------------ */

    struct EnhPresetTier {
        int preset;
        const char *label;
        const char *blurb;
    };
#if MP6_ENH_MOBILE_PRESETS
    /* Phones: the same four tiers with phone values (mp6_enhancements.c). */
    constexpr std::array<EnhPresetTier, 4> kEnhPresetTiers = { {
        { MP6_ENH_PRESET_VANILLA, "Original",
          "The classic 4:3 picture, original shadows and 60 FPS. Lightest on battery." },
        { MP6_ENH_PRESET_VANILLA_PLUS, "Classic+",
          "Keep the 4:3 picture, with smoother motion, cleaner edges and sharper shadows." },
        { MP6_ENH_PRESET_MODERN, "Modern",
          "Fill the screen, with smoother motion, cleaner edges and sharper shadows. "
          "Made to keep up with fast phone screens. Recommended." },
        { MP6_ENH_PRESET_MODERN_PLUS, "Modern+",
          "Modern with per-pixel lighting, 8x shadows, a subtle glow, and sharper "
          "textures and art. Needs a recent high-end phone and runs it warmer." },
    } };
#else
    constexpr std::array<EnhPresetTier, 4> kEnhPresetTiers = { {
        { MP6_ENH_PRESET_VANILLA, "Original",
          "The classic 4:3 picture, original shadows and 60 FPS." },
        { MP6_ENH_PRESET_VANILLA_PLUS, "Classic+",
          "Keep the 4:3 picture, with smoother motion and cleaner edges." },
        { MP6_ENH_PRESET_MODERN, "Modern",
          "Fill a wide screen, with smoother motion and cleaner edges. Recommended." },
        { MP6_ENH_PRESET_MODERN_PLUS, "Modern+",
          "Modern with the best picture your device can draw: per-pixel lighting, the sharpest "
          "shadows, sharper textures and art, depth of field, and DLAA, XeSS or FSR anti-aliasing "
          "when your graphics card has it. Needs a fast GPU." },
    } };
#endif


    Rml::String preset_label()
    {
        for (const auto &tier : kEnhPresetTiers) {
            if (tier.preset == enh_preset_current()) return tier.label;
        }
        return "Custom";
    }

    /* Every enhancement row's "modified" dot means DIFFERS FROM WHAT THE PORT
     * SHIPS -- i.e. from the default preset, not from the retail value. A dot
     * on "Widescreen: On" in a Modern-default build would be noise. */
    Mp6EnhValues enh_shipped()
    {
        Mp6EnhValues v;
        mp6_enh_defaults(&v);
        return v;
    }

    /* Anti-Aliasing is the one switch whose selection can take effect NOW or
     * next launch depending on what this session initialized with; both the
     * AA row and a preset press go through here so the two can never drift.
     * See mp6_launcher_aa_apply_live()'s contract in launcher_core.cpp. */
    void enh_apply_aa_live(int mode)
    {
        if (mp6_launcher_aa_apply_live(mode)) {
            aurora_set_post_aa(mode == MP6_AA_FXAA ? AURORA_POST_AA_FXAA : AURORA_POST_AA_NONE);
        }
    }

    /* Widescreen's live half, shared by its own row and by a preset press.
     * Order matters: the policy call reads mp6_widescreen_enabled(). Not done
     * pre-boot (prelaunch instance) -- A5 keeps the content-fit policy off
     * until right before GameMain so the launcher never letterboxes itself;
     * main_native.c applies the config value on boot as always. */
    void enh_apply_widescreen_live(bool value, bool inGame)
    {
        apply_display();
        if (inGame) {
            mp6_widescreen_set_enabled(value ? 1 : 0);
            mp6_bridge_apply_content_aspect_policy(1);
        }
    }

    /* Selecting a preset writes all six values and applies the two that have
     * a live half. The rows themselves need no rebuild: every row re-reads its
     * getValue each frame (SelectButton::update), so pressing a
     * preset visibly moves all six -- and rebuilding the tab from inside a
     * button's own event handler would destroy the element dispatching it. */
    void enh_preset_press(int preset, bool inGame)
    {
        enh_preset_apply(preset);
        /* cfg_save() FIRST, because it is also the publish: it hands the six
         * new values to the enhancements seam. Only after that do
         * mp6_enh_widescreen() / mp6_enh_aa_mode() describe this press -- and
         * reading the answers back through the seam rather than straight off
         * cfg() is what keeps a set MP6_ENH_* / MP6_ENH_PRESET lever winning
         * over a preset button, which is the priority the rows themselves
         * claim.  (The individual rows do not need this: each is greyed out
         * while its own lever is set, so its value IS the answer.) */
        cfg_save();
        enh_apply_widescreen_live(mp6_enh_widescreen() != 0, inGame);
        enh_apply_aa_live(mp6_enh_aa_mode());
    }

    /* Their backend name/id tables, kept verbatim. */
    bool try_parse_backend(std::string_view backend, AuroraBackend &outBackend)
    {
        if (backend == "auto") {
            outBackend = BACKEND_AUTO;
            return true;
        }
        if (backend == "d3d11") {
            outBackend = BACKEND_D3D11;
            return true;
        }
        if (backend == "d3d12") {
            outBackend = BACKEND_D3D12;
            return true;
        }
        if (backend == "metal") {
            outBackend = BACKEND_METAL;
            return true;
        }
        if (backend == "vulkan") {
            outBackend = BACKEND_VULKAN;
            return true;
        }
        if (backend == "opengl") {
            outBackend = BACKEND_OPENGL;
            return true;
        }
        if (backend == "opengles") {
            outBackend = BACKEND_OPENGLES;
            return true;
        }
        if (backend == "webgpu") {
            outBackend = BACKEND_WEBGPU;
            return true;
        }
        if (backend == "null") {
            outBackend = BACKEND_NULL;
            return true;
        }

        return false;
    }

    std::string_view backend_name(AuroraBackend backend)
    {
        switch (backend) {
            default:
                return "Auto";
            case BACKEND_D3D12:
                return "D3D12";
            case BACKEND_D3D11:
                return "D3D11";
            case BACKEND_METAL:
                return "Metal";
            case BACKEND_VULKAN:
                return "Vulkan";
            case BACKEND_OPENGL:
                return "OpenGL";
            case BACKEND_OPENGLES:
                return "OpenGL ES";
            case BACKEND_WEBGPU:
                return "WebGPU";
            case BACKEND_NULL:
                return "Null";
        }
    }

    std::string_view backend_id(AuroraBackend backend)
    {
        switch (backend) {
            default:
                return "auto";
            case BACKEND_D3D12:
                return "d3d12";
            case BACKEND_D3D11:
                return "d3d11";
            case BACKEND_METAL:
                return "metal";
            case BACKEND_VULKAN:
                return "vulkan";
            case BACKEND_OPENGL:
                return "opengl";
            case BACKEND_OPENGLES:
                return "opengles";
            case BACKEND_WEBGPU:
                return "webgpu";
            case BACKEND_NULL:
                return "null";
        }
    }

    std::vector<AuroraBackend> available_backends()
    {
        std::vector<AuroraBackend> backends;
        backends.emplace_back(BACKEND_AUTO);
        size_t backendCount = 0;
        const AuroraBackend *raw = aurora_get_available_backends(&backendCount);
        for (size_t i = 0; i < backendCount; ++i) {
            /* [MP6] do not expose NULL; unlike partyboard we KEEP D3D11 --
             * their exclusion was an MP4-specific workaround, our port
             * supports it (L3 decision, retained). */
            if (raw[i] != BACKEND_NULL) {
                backends.emplace_back(raw[i]);
            }
        }
        return backends;
    }

    AuroraBackend configured_backend()
    {
        AuroraBackend configuredBackend = BACKEND_AUTO;
        if (!try_parse_backend(cfg().backend, configuredBackend)) {
            configuredBackend = BACKEND_AUTO;
        }
        return configuredBackend;
    }

    /* Their config_bool_select helper, with the ConfigVar<bool>& swapped for
     * getter/setter lambdas over our flat config ([MP6]); shape and
     * register_control wiring unchanged. */
    struct ConfigBoolProps {
        Rml::String key;
        Rml::String helpText;
        std::function<bool()> getValue;
        std::function<void(bool)> setValue;
        std::function<bool()> isDisabled;
        std::function<bool()> isModified;
    };

    SelectButton &config_bool_select(Pane &list, ConfigBoolProps props)
    {
        auto &button = list.add_child<BoolButton>(BoolButton::Props {
            .key = std::move(props.key),
            .getValue = props.getValue,
            .setValue =
                [get = props.getValue, set = std::move(props.setValue)](bool value) {
                    if (value == get()) {
                        return;
                    }
                    set(value);
                    cfg_save();
                },
            .isDisabled = std::move(props.isDisabled),
            .isModified = std::move(props.isModified),
        });
        list.register_control(button, [helpText = std::move(props.helpText)](SettingDetails &details) {
            details.add_rml(helpText);
        });
        return button;
    }

#if defined(_WIN32) && !defined(MP6_SETTINGS_TOUCH_QA)
    constexpr bool kRayTracingMenu = true;
#else
    constexpr bool kRayTracingMenu = false;
#endif
    constexpr const char *kLightingModes[] = { "Original", "Per-pixel" };
    constexpr const char *kAmbientOcclusionModes[] = { "Off", "Subtle", "Strong" };
    constexpr const char *kRayTracedLabel = "Ray Traced";

    struct RayTracedSelectProps {
        const char *key;
        std::span<const char *const> rasterModes;
        int Mp6LauncherConfig::*rasterPreference;
        int Mp6LauncherConfig::*rayTracingPreference;
        const char *rasterOverrideEnv;
        int (*effectiveRasterMode)();
        int (*rayTracingOverride)();
        bool (*rayTracingSupported)();
        const char *rasterHelp;
        const char *rayTracingHelp;
        const char *liveHelp;
    };

    void ray_traced_select(Pane &list, RayTracedSelectProps props)
    {
        const int rayTracedMode = int(props.rasterModes.size());
        const auto supported = [check = props.rayTracingSupported] { return kRayTracingMenu && check(); };
        const auto current = [props, supported, rayTracedMode] {
            const int overrideValue = props.rayTracingOverride();
            if (supported() && (overrideValue < 0 ? cfg().*props.rayTracingPreference : overrideValue)) {
                return rayTracedMode;
            }
            return std::getenv(props.rasterOverrideEnv) ? props.effectiveRasterMode() : cfg().*props.rasterPreference;
        };
        const auto select = [props, rayTracedMode](int mode) {
            if (kRayTracingMenu) cfg().*props.rayTracingPreference = mode == rayTracedMode;
            // Keep the chosen raster setting available when ray tracing cannot run.
            if (mode < rayTracedMode) cfg().*props.rasterPreference = mode;
        };
        auto &row = list.add_select_button({
            .key = props.key,
            .getValue = [props, current, rayTracedMode] {
                const int mode = current();
                return Rml::String { mode == rayTracedMode ? kRayTracedLabel : props.rasterModes[mode] };
            },
            .isDisabled = [props] { return std::getenv(props.rasterOverrideEnv) || props.rayTracingOverride() >= 0; },
            .isModified = [props] {
                return (cfg().*props.rasterPreference != 0) ||
                    (kRayTracingMenu && cfg().*props.rayTracingPreference != 0);
            },
        });
        list.register_control(row, [props, current, select, supported, rayTracedMode](SettingDetails &details) {
            const bool canUseRayTracing = supported();
            const int choiceCount = rayTracedMode + int(canUseRayTracing);
            for (int mode = 0; mode < choiceCount; ++mode) {
                details.add_choice({
                    .text = mode == rayTracedMode ? kRayTracedLabel : props.rasterModes[mode],
                    .isSelected = [current, mode] { return current() == mode; },
                    .isDefault = mode == 0,
                    .apply = [select, supported, rayTracedMode, mode] {
                        if (mode == rayTracedMode && !supported()) return;
                        select(mode);
                        cfg_save();
                    },
                });
            }
            Rml::String help = props.rasterHelp;
            if (kRayTracingMenu) {
                help += canUseRayTracing
                    ? props.rayTracingHelp
                    : " Hardware ray tracing needs a compatible GPU and the Direct3D 12 graphics driver.";
            }
            help += props.liveHelp;
            details.add_rml(help);
        });
        // A saved Ray Traced choice can be modified even when its fallback is the default.
        row.on_reset([select] {
            select(0);
            cfg_save();
            return true;
        });
    }

    /* [MP6] Save States tab: one status string per slot file. The probe is
     * header-only (savestate.c), so a stale-binary slot reads as
     * "incompatible (other build)" here instead of a raw console error. */
    Rml::String slot_status(const char *path)
    {
        SDL_PathInfo info;
        if (!SDL_GetPathInfo(path, &info) || info.type != SDL_PATHTYPE_FILE) {
            return "empty";
        }
        const int probe = mp6_savestate_probe(path);
        if (probe == MP6_SAVESTATE_ERR_BINARY_MISMATCH) {
            return "from another version";
        }
        if (probe != MP6_SAVESTATE_OK) {
            return "cannot be read";
        }
        SDL_DateTime dt;
        if (SDL_TimeToDateTime(info.modify_time, &dt, true)) {
            return fmt::format("{:04}-{:02}-{:02} {:02}:{:02}", dt.year, dt.month, dt.day, dt.hour, dt.minute);
        }
        return "saved";
    }

// Keep the visible section order in build_picture(). Callbacks installed
// here outlive these builders, so capture option values by value.
namespace picture {

void preset(Pane &list, bool inGame)
{
    // Each group is printed under a ruled heading (StorybookState::layout pages them).
    list.add_section("Preset");
    list.register_control(list.add_select_button({
                                  .key = "Preset",
                                  .getValue = [] { return preset_label(); },
                                  .isModified = [] { return enh_preset_current() != MP6_ENH_PRESET_DEFAULT; },
                              }),
        [inGame](SettingDetails &details) {
            for (const auto &tier : kEnhPresetTiers) {
                details.add_choice({
                    .text = tier.label,
                    .isSelected = [preset = tier.preset] { return enh_preset_current() == preset; },
                    .isDefault = tier.preset == MP6_ENH_PRESET_DEFAULT,
                    .apply = [preset = tier.preset, inGame] { enh_preset_press(preset, inGame); },
                });
            }
            Rml::String help = "<br/>Choose a starting point, then adjust settings to taste.<br/>";
            for (const auto &tier : kEnhPresetTiers) {
                help += fmt::format("<br/><b>{}:</b> {}<br/>", escape(tier.label),
                    escape(tier.blurb));
            }
            help += "<br/>Also sets More Sound Effects (Sound) and Extra Memory (Extras). "
                    "Memory changes need a restart during play."
#ifndef MP6_AURORA_LIVE_AA
                    " Some anti-aliasing changes do too."
#endif
                    ;
            details.add_rml(help);
        });
}

void look(Pane &list, bool inGame)
{
    list.add_section("Look");
    config_bool_select(list,
        {
            .key = "Widescreen",
            .helpText = "Fill wide screens without stretching the picture. Turn off for the original 4:3 view.<br/><br/>Some scenes finish adjusting when you enter the next area.",
            .getValue = [] { return cfg().widescreen != 0; },
            .setValue =
                [inGame](bool value) {
                    cfg().widescreen = value ? 1 : 0;
                    enh_apply_widescreen_live(value, inGame);
                },
            .isDisabled = [] { return getenv("MP6_FREE_ASPECT") != NULL || getenv("MP6_ENH_WIDESCREEN") != NULL; },
            .isModified = [] { return cfg().widescreen != enh_shipped().widescreen; },
        });

    ray_traced_select(list, {
        .key = "Lighting",
        .rasterModes = kLightingModes,
        .rasterPreference = &Mp6LauncherConfig::perPixelLighting,
        .rayTracingPreference = &Mp6LauncherConfig::rtShadows,
        .rasterOverrideEnv = "MP6_PER_PIXEL_LIGHTING",
        .effectiveRasterMode = [] { return int(aurora_per_pixel_lighting()); },
        .rayTracingOverride = mp6_rt_shadows_launch_override,
        .rayTracingSupported = aurora_rt_shadows_supported,
        .rasterHelp = "<br/>Choose how the game's lights shade characters and scenery."
                      "<br/><br/><b>Original</b> lights each corner of a model, like the GameCube. "
                      "<b>Per-pixel</b> gives smoother shading and rounder highlights.",
        .rayTracingHelp = " <b>Ray Traced</b> uses hardware ray tracing for lighting and shadows in supported scenes.",
        .liveHelp = "<br/><br/>Applies during play. The first scenes after a change may stutter "
                    "briefly while shaders are prepared.",
    });

    const auto rayShadowEdges = [] {
        return kRayTracingMenu && mp6_rt_shadows_enabled() && aurora_rt_shadows_supported();
    };
#if defined(_WIN32) && !defined(MP6_SETTINGS_TOUCH_QA)
    config_bool_select(list, {
        .key = "Global Illumination",
        .helpText = "With <b>Ray Traced</b> lighting, colored light bounces once from nearby surfaces "
                    "onto characters and scenery.<br/><br/>Uses additional GPU time. "
                    "You can adjust Ambient Occlusion separately.",
        .getValue = [rayShadowEdges] { return rayShadowEdges() && mp6_rt_gi_enabled(); },
        .setValue = [](bool value) { cfg().rtGi = value; },
        .isDisabled = [rayShadowEdges] { return !rayShadowEdges() || mp6_rt_gi_launch_override() >= 0; },
        .isModified = [] { return cfg().rtGi != 0; },
    });
    config_bool_select(list, {
        .key = "PBR Materials",
        .helpText = "With <b>Global Illumination</b> on, metal reflects its surroundings and "
                    "rough surfaces spread the light. Uses the original textures and traced "
                    "reflections.<br/><br/>Requires additional GPU time.",
        .getValue = [rayShadowEdges] { return rayShadowEdges() && mp6_rt_pbr_enabled(); },
        .setValue = [](bool value) { cfg().rtPbr = value; },
        .isDisabled = [rayShadowEdges] {
            return !rayShadowEdges() || !mp6_rt_gi_enabled() || mp6_rt_pbr_launch_override() >= 0;
        },
        .isModified = [] { return cfg().rtPbr != 0; },
    });
#endif
    auto &shadowQuality = list.add_select_button({
        .key = "Shadow Quality",
        .getValue = [rayShadowEdges] {
            if (rayShadowEdges()) return Rml::String { mp6_shadow_soft_edges() ? "Soft" : "Sharp" };
            return Rml::String { cfg().shadowQuality < 4 ? fmt::format("{}x", cfg().shadowQuality)
                    : fmt::format("{}x {}", cfg().shadowQuality, cfg().shadowSoft ? "Soft" : "Sharp") };
        },
        .isDisabled = [rayShadowEdges] {
            if (rayShadowEdges()) return std::getenv("MP6_SHADOW_SOFT") != nullptr;
            return std::getenv("MP6_SHADOW_QUALITY") || std::getenv("MP6_ENH_SHADOW_QUALITY");
        },
        .isModified = [rayShadowEdges] {
            return cfg().shadowSoft != 1 ||
                   (!rayShadowEdges() && cfg().shadowQuality != enh_shipped().shadowQuality);
        },
    });
    list.register_control(shadowQuality, [rayShadowEdges](SettingDetails &details) {
            if (rayShadowEdges()) {
                for (bool soft : { false, true }) {
                    details.add_choice({
                        .text = soft ? "Soft" : "Sharp",
                        .isSelected = [soft] { return bool(mp6_shadow_soft_edges()) == soft; },
                        .isDefault = soft,
                        .apply = [soft] { cfg().shadowSoft = soft; cfg_save(); },
                    });
                }
                details.add_rml("<br/><b>Soft</b> keeps shadows tight at contact and softens their edges "
                             "as the caster moves farther from the surface. "
                             "<b>Sharp</b> gives shadows a hard edge and uses fewer rays.");
                return;
            }
            // One ordered list, lowest to highest, so the book's arrows
            // stop at 16x Soft. Edges only exist from 4x up.
            struct ShadowChoice { int scale; int soft; };
            for (const ShadowChoice choice : { ShadowChoice { 1, -1 }, ShadowChoice { 4, 0 }, ShadowChoice { 4, 1 },
#if MP6_ENH_MOBILE_PRESETS
                                               ShadowChoice { 8, 0 }, ShadowChoice { 8, 1 },
#endif
                                               ShadowChoice { 16, 0 }, ShadowChoice { 16, 1 } }) {
                details.add_choice({
                    .text = choice.soft < 0 ? Rml::String { "1x (Original)" }
                                            : fmt::format("{}x {}", choice.scale, choice.soft ? "Soft" : "Sharp"),
                    .isSelected = [choice] {
                        return cfg().shadowQuality == choice.scale &&
                               (choice.soft < 0 || cfg().shadowSoft == choice.soft);
                    },
                    .isDefault = choice.scale == enh_shipped().shadowQuality && choice.soft != 0,
                    .apply = [choice] {
                        cfg().shadowQuality = choice.scale;
                        if (choice.soft >= 0) cfg().shadowSoft = choice.soft;
                        cfg_save();
                    },
                });
            }
            details.add_rml("<br/>Make supported character shadows sharper. 1x is the original "
                         "quality; 4x is recommended. 16x uses more memory and "
                         "may lower FPS.<br/><br/><b>Soft</b> edges fade like the original "
                         "shadows without their jagged steps; <b>Sharp</b> keeps every detail. "
                         "Edges apply from 4x up.<br/><br/>Changes apply during play. If your "
                         "device cannot fit the selected quality, the game uses a lower setting.");
        });
    // Lighting can switch the choice list while this chapter stays open.
    shadowQuality.step_availability([rayShadowEdges](int direction) {
        if (rayShadowEdges()) return bool(mp6_shadow_soft_edges()) == (direction < 0);
        return direction < 0 ? cfg().shadowQuality != 1
                             : cfg().shadowQuality != 16 || !cfg().shadowSoft;
    });

    ray_traced_select(list, {
        .key = "Ambient Occlusion",
        .rasterModes = kAmbientOcclusionModes,
        .rasterPreference = &Mp6LauncherConfig::ambientOcclusion,
        .rayTracingPreference = &Mp6LauncherConfig::rtAo,
        .rasterOverrideEnv = "MP6_ENH_AMBIENT_OCCLUSION",
        .effectiveRasterMode = mp6_enh_ambient_occlusion,
        .rayTracingOverride = mp6_rt_ao_launch_override,
        .rayTracingSupported = aurora_rt_ao_supported,
        .rasterHelp = "<br/>Add soft shading where characters and scenery meet."
                      "<br/><br/><b>Subtle</b> keeps a lighter look. "
                      "<b>Strong</b> makes the shading more noticeable.",
        .rayTracingHelp = " <b>Ray Traced</b> also uses geometry hidden behind other surfaces.",
        .liveHelp = "<br/><br/>Applies during play. May lower FPS and use more battery.",
    });
}

void effects(Pane &list)
{
    list.add_section("Effects");
    list.register_control(list.add_select_button({
                                  .key = "Bloom",
                                  .getValue = [] { return Rml::String { cfg().bloom == 2 ? "Strong" : cfg().bloom == 1 ? "Subtle" : "Off" }; },
                                  .isDisabled = [] { return getenv("MP6_ENH_BLOOM") != nullptr; },
                                  .isModified = [] { return cfg().bloom != enh_shipped().bloom; },
                              }),
        [](SettingDetails &details) {
            for (const int level : { 0, 1, 2 }) {
                details.add_choice({
                    .text = level == 2 ? "Strong" : level == 1 ? "Subtle" : "Off",
                    .isSelected = [level] { return cfg().bloom == level; },
                    .isDefault = level == enh_shipped().bloom,
                    .apply = [level] {
                        cfg().bloom = level;
                        cfg_save();
                    },
                });
            }
            details.add_rml("<br/>Let bright lights, sparkles and sunlit spots glow softly, with "
                         "highlights that fade to white instead of clipping. <b>Subtle</b> keeps "
                         "the original look; <b>Strong</b> gives a softer, dreamier picture."
                         "<br/><br/>Applies during play. Off shows the original picture.");
        });

    list.register_control(list.add_select_button({
                                  .key = "Camera Effects",
                                  .getValue = [] { return Rml::String { camera_effects_label(cfg().cameraEffects) }; },
                                  .isDisabled = [] { return getenv("MP6_ENH_CAMERA_EFFECTS") != nullptr; },
                                  .isModified = [] { return cfg().cameraEffects != 0; },
                              }),
        [](SettingDetails &details) {
#ifdef __EMSCRIPTEN__
            /* Web: depth of field only (mp6_enh_motion_blur). */
            for (const int value : { 0, 1 }) {
#else
            for (const int value : { 0, 1, 2, 3 }) {
#endif
                details.add_choice({
                    .text = camera_effects_label(value),
                    .isSelected = [value] { return cfg().cameraEffects == value; },
                    .isDefault = value == 0,
                    .apply = [value] {
                        cfg().cameraEffects = value;
                        cfg_save();
                    },
                });
            }
#ifdef __EMSCRIPTEN__
            details.add_rml("<br/><b>Depth of Field</b> softens distant scenery, so the board in "
                         "front of you stands out. Menus, text and the dice are never blurred."
                         "<br/><br/>Applies during play. May lower FPS and use more battery.");
#else
            details.add_rml("<br/><b>Depth of Field</b> softens distant scenery, so the board in "
                         "front of you stands out. "
                         "<b>Motion Blur</b> blurs fast camera moves and spins slightly. Menus, "
                         "text and the dice are never blurred."
                         "<br/><br/>Motion Blur does not work with the <b>Sharp</b> anti-aliasing "
                         "setting. Applies during play. May lower FPS and use more battery.");
#endif
        });
}

void sharpness(Pane &list)
{
    list.add_section("Sharpness");
    list.register_control(list.add_select_button({
                                  .key = "Edge Smoothing",
                                  .getValue =
                                      [] {
                                          for (const auto &p : kAaPresets) {
                                              if (cfg().aa == p.mode) {
                                                  return Rml::String { p.mode == MP6_AA_FXAA ? "Fast" :
                                                      p.mode == MP6_AA_MSAA4X ? "Sharp" :
                                                      p.mode == MP6_AA_SSAA15 ? "Ultra 1.5x" :
                                                      p.mode == MP6_AA_SSAA2X ? "Ultra 2x" : "Off" };
                                              }
                                          }
                                          for (const auto &o : kUpscalerOptions) {
                                              if (cfg().aa == o.mode) {
                                                  return Rml::String { upscaler_label(o, true) };
                                              }
                                          }
                                          return Rml::String { "Off" };
                                      },
                                  .isDisabled = [] { return getenv("MP6_MSAA") != NULL || getenv("MP6_FXAA") != NULL || getenv("MP6_SSAA") != NULL || getenv("MP6_ENH_AA") != NULL; },
                                  .isModified = [] { return cfg().aa != enh_shipped().aa; },
                              }),
        [](SettingDetails &details) {
            for (const auto &preset : kAaPresets) {
                details.add_choice({
                    .text = preset.label,
                    .isSelected = [mode = preset.mode] { return cfg().aa == mode; },
                    .isDefault = preset.mode == enh_shipped().aa,
                    .apply = [mode = preset.mode] {
                        cfg().aa = mode;
                        enh_apply_aa_live(mode);
                        cfg_save();
                    },
                });
            }
            for (const auto &option : kUpscalerOptions) {
                if (!upscaler_available(option.kind)) continue;
                details.add_choice({
                    .text = Rml::String { upscaler_label(option, false) },
                    .isSelected = [mode = option.mode] { return cfg().aa == mode; },
                    .isDefault = option.mode == enh_shipped().aa,
                    .apply = [mode = option.mode] {
                        cfg().aa = mode;
                        enh_apply_aa_live(mode);
                        cfg_save();
                    },
                });
            }
            details.add_rml("<br/>Smooth jagged edges. <b>Fast</b> is best for performance but "
                         "can soften the picture. <b>Sharp</b> keeps edges clearer but is "
                         "more demanding."
#if !defined(__ANDROID__) && !defined(MP6_SETTINGS_TOUCH_QA)
                         " <b>Ultra</b> gives the cleanest picture and uses the most power."
#else
                         "<br/><br/>If Sharp causes slowdowns, choose Fast or Off."
#endif
                         "<br/><br/>Upscalers draw the game at a lower resolution and rebuild a sharp "
                         "picture, for higher frame rates. <b>DLAA</b> and <b>Native AA</b> keep the "
                         "full resolution for the cleanest edges. <b>FSR 1</b> works everywhere; "
                         "<b>DLSS</b>, <b>XeSS</b> and <b>FSR</b> only show when your graphics card can "
                         "run them."
#ifdef MP6_AURORA_LIVE_AA
                         "<br/><br/>Applies during play. Switching modes may briefly pause the picture."
#else
                         "<br/><br/>Some changes need a restart. The menu will tell you when one is needed."
#endif
            );
        });

    list.register_control(list.add_select_button({
                                  .key = "Texture Sharpness",
                                  .getValue = [] { return Rml::String { cfg().anisotropy > 1 ? fmt::format("{}x", cfg().anisotropy) : "Off" }; },
                                  .isModified = [] { return cfg().anisotropy != 1; },
                              }),
        [](SettingDetails &details) {
            for (const int level : { 1, 2, 4, 8, 16 }) {
                details.add_choice({
                    .text = level > 1 ? fmt::format("{}x", level) : "Off",
                    .isSelected = [level] { return cfg().anisotropy == level; },
                    .isDefault = level == 1,
                    .apply = [level] {
                        cfg().anisotropy = level;
                        mp6_launcher_apply_texture_filtering();
                        cfg_save();
                    },
                });
            }
            details.add_rml("<br/>Keep floors, boards and paths sharp where they stretch away "
                         "from the camera. Off keeps the original look; 16x is the sharpest."
                         "<br/><br/>Applies during play. Turning it on or off reloads the "
                         "scene's textures, which can pause the picture for a moment. Uses "
                         "a little more memory.");
        });

    list.register_control(list.add_select_button({
                                  .key = "2D Art Upscaling",
                                  .getValue = [] { return Rml::String { cfg().textureUpscale > 1 ? fmt::format("{}x", cfg().textureUpscale) : "Off" }; },
                                  .isModified = [] { return cfg().textureUpscale != 1; },
                              }),
        [](SettingDetails &details) {
            for (const int scale : { 1, 2, 3, 4 }) {
                details.add_choice({
                    .text = scale > 1 ? fmt::format("{}x", scale) : "Off",
                    .isSelected = [scale] { return cfg().textureUpscale == scale; },
                    .isDefault = scale == 1,
                    .apply = [scale] {
                        cfg().textureUpscale = scale;
                        mp6_launcher_apply_texture_filtering();
                        cfg_save();
                    },
                });
            }
            details.add_rml("<br/>Redraw menus, text, icons and other 2D art at a higher "
                         "resolution, with smooth, clean edges. Off keeps the original "
                         "pixels."
                         "<br/><br/>Higher settings give smoother curves and use more "
                         "memory. Applies during play.");
        });
}

void motion(Pane &list)
{
    list.add_section("Motion");
    // One selector over two saved keys: video.unlocked_fps (on/off) and
    // video.frame_blending (which in-between frame style; Smooth by default).
    //   0 Off        -- present == tick
    //   1 Responsive -- predict ahead from the last two game frames
    //   2 Smooth     -- blend the last two game frames, one frame later
    list.register_control(list.add_select_button({
                                  .key = "Unlocked FPS",
                                  .getValue = [] { return Rml::String { !cfg().unlockedFps ? "Off" : cfg().smoothFrames ? "Smooth" : "Responsive" }; },
                                  .isDisabled = [] { return getenv("MP6_UNLOCKED_FPS") != NULL || getenv("MP6_ENH_UNLOCKED_FPS") != NULL; },
                                  .isModified = [] { return cfg().unlockedFps != enh_shipped().unlockedFps || cfg().smoothFrames != 1; },
                              }),
        [](SettingDetails &details) {
            for (const int mode : { 0, 1, 2 }) {
                details.add_choice({
                    .text = mode == 2 ? "Smooth" : mode == 1 ? "Responsive" : "Off",
                    .isSelected = [mode] {
                        const int cur = !cfg().unlockedFps ? 0 : cfg().smoothFrames ? 2 : 1;
                        return cur == mode;
                    },
                    .isDefault = mode == (enh_shipped().unlockedFps ? 2 : 0),
                    .apply = [mode] {
                        cfg().unlockedFps = mode != 0 ? 1 : 0;
                        if (mode != 0) cfg().smoothFrames = mode == 2 ? 1 : 0;
                        cfg_save();
                    },
                });
            }
            details.add_rml("<br/>Show extra frames between the game's 60 updates a second, so "
                         "motion looks smoother. The game's speed does not change. Some game "
                         "effects still update at 60 FPS."
                         "<br/><br/><b>Responsive</b> predicts each extra frame from the last "
                         "two game frames, for the lowest input delay. <b>Smooth</b> blends "
                         "between the last two game frames instead, so movement never "
                         "overshoots, but input shows up one game frame (about 17 ms) later."
                         "<br/><br/>Uses more power. Off "
                         "saves battery. Fast Forward takes priority when enabled in Extras.");
        });

#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) /* web: fixed present mode (mp6_display_set_vsync) */
#define MP6_SETTINGS_VSYNC_ROW "Match the frame rate to your screen to prevent horizontal tearing. Turn off for higher FPS, but tearing may appear. Your device may still limit the frame rate."
#endif
#ifdef MP6_SETTINGS_VSYNC_ROW
    config_bool_select(list,
        {
            .key = "VSync",
            .helpText = MP6_SETTINGS_VSYNC_ROW,
            .getValue = [] { return cfg().vsync != 0; },
            .setValue = [](bool value) {
                cfg().vsync = value ? 1 : 0;
                mp6_display_set_vsync(value ? 1 : 0);
            },
            .isModified = [] { return cfg().vsync != 1; },
        });
#endif


    config_bool_select(list, {
        .key = "Show FPS Counter",
        .helpText = "Show the current frame rate as a number in the corner while playing.",
        .getValue = [] { return cfg().showFps != 0; },
        .setValue = [](bool value) { cfg().showFps = value ? 1 : 0; },
        .isModified = [] { return cfg().showFps != 0; },
    });
}


void display(Pane &list)
{
#if !defined(__ANDROID__) && !defined(MP6_SETTINGS_TOUCH_QA)
    list.add_section("Display");
    list.register_control(list.add_select_button({
                                  .key = "Window Mode",
                                  .getValue =
                                      [] {
                                          return Rml::String { cfg().windowMode == MP6_WINMODE_FULLSCREEN ? "Fullscreen" : "Windowed" };
                                      },
                                  .isModified = [] { return cfg().windowMode != MP6_WINMODE_WINDOWED; },
                              }),
        [](SettingDetails &details) {
            details.add_choice({
                .text = "Windowed",
                .isSelected = [] { return cfg().windowMode == MP6_WINMODE_WINDOWED; },
                .isDefault = true,
                .apply = [] {
                    cfg().windowMode = MP6_WINMODE_WINDOWED;
                    cfg_save();
                    apply_display();
                },
            });
            details.add_choice({
                .text = "Fullscreen",
                .isSelected = [] { return cfg().windowMode == MP6_WINMODE_FULLSCREEN; },
                .apply = [] {
                    cfg().windowMode = MP6_WINMODE_FULLSCREEN;
                    cfg_save();
                    apply_display();
                },
            });
            details.add_rml("<br/>Fill your screen, or play in a resizable window. Changes apply immediately.");
        });

    list.register_control(list.add_select_button({
                                  .key = "Window Size",
                                  .getValue =
                                      [] {
                                          for (const auto &p : kWindowSizePresets) {
                                              if (cfg().windowScale == p.scale) {
                                                  return Rml::String { p.label };
                                              }
                                          }
                                          return Rml::String { fmt::format("{:g}\xC3\x97", cfg().windowScale) };
                                      },
                                  .isDisabled = [] { return cfg().windowMode == MP6_WINMODE_FULLSCREEN; },
                                  .isModified = [] { return cfg().windowScale != 0.0f; },
                              }),
        [](SettingDetails &details) {
            for (const auto &preset : kWindowSizePresets) {
                details.add_choice({
                    .text = preset.label,
                    .isSelected = [scale = preset.scale] { return cfg().windowScale == scale; },
                    .isDefault = preset.scale == 0.0f,
                    .apply = [scale = preset.scale] {
                        cfg().windowScale = scale;
                        cfg_save();
                        apply_display();
                    },
                });
            }
            details.add_rml("<br/>Resize the game window. Smaller windows can improve performance. Available in Windowed mode.");
        });

    list.register_control(list.add_select_button({
                                  .key = "Display",
                                  .getValue =
                                      [] {
                                          if (SDL_strcasecmp(cfg().display, "auto") == 0) {
                                              return Rml::String { "Auto (highest refresh)" };
                                          }
                                          if (SDL_strcasecmp(cfg().display, "primary") == 0) {
                                              return Rml::String { "Primary" };
                                          }
                                          return Rml::String { cfg().display };
                                      },
                                  .isModified = [] { return SDL_strcasecmp(cfg().display, "auto") != 0; },
                              }),
        [](SettingDetails &details) {
            details.add_choice({
                .text = "Auto (highest refresh)",
                .isSelected = [] { return SDL_strcasecmp(cfg().display, "auto") == 0; },
                .isDefault = true,
                .apply = [] {
                    select_display("auto");
                },
            });
            details.add_choice({
                .text = "Primary",
                .isSelected = [] { return SDL_strcasecmp(cfg().display, "primary") == 0; },
                .apply = [] {
                    select_display("primary");
                },
            });
            int count = 0;
            SDL_DisplayID *ids = SDL_GetDisplays(&count);
            if (ids != nullptr) {
                for (int i = 0; i < count; ++i) {
                    const char *rawName = SDL_GetDisplayName(ids[i]);
                    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(ids[i]);
                    if (rawName == nullptr || rawName[0] == '\0') continue;
                    const Rml::String name { rawName };
                    Rml::String label = name;
                    if (mode != nullptr) {
                        double hz = (mode->refresh_rate_denominator > 0 && mode->refresh_rate_numerator > 0)
                                        ? (double)mode->refresh_rate_numerator / (double)mode->refresh_rate_denominator
                                        : (double)mode->refresh_rate;
                        label = fmt::format("{} ({:.0f} Hz)", name, hz);
                    }
                    details.add_choice({
                        .text = label,
                        .isSelected = [name] { return SDL_strcasecmp(cfg().display, name.c_str()) == 0; },
                        .apply = [name] {
                            select_display(name.c_str());
                        },
                    });
                }
                SDL_free(ids);
            }
            details.add_rml("<br/>Choose which monitor shows the game. Auto picks your fastest screen. The window moves immediately.");
        });

#ifndef __EMSCRIPTEN__
    config_bool_select(list,
        {
            .key = "HDR",
            .helpText = "Use your display's HDR brightness, so highlights shine brighter. The "
                        "rest of the picture keeps the brightness Windows gives other apps."
                        "<br/><br/>Needs HDR turned on in Windows display settings for the screen "
                        "the game is on.",
            .getValue = [] { return cfg().hdr != 0; },
            .setValue = [](bool value) {
                cfg().hdr = value ? 1 : 0;
                aurora_set_hdr(value ? 1 : 0);
            },
            .isDisabled = [] { return aurora_hdr_supported() == 0 || getenv("MP6_HDR") != nullptr; },
            .isModified = [] { return cfg().hdr != 0; },
        });
#endif
#endif
}

} // namespace picture
} // namespace

void SettingsWindow::build_picture(Pane &list)
{
    picture::display(list);
    picture::preset(list, mInGame);
    picture::look(list, mInGame);
    picture::effects(list);
    picture::sharpness(list);
    picture::motion(list);
}

void SettingsWindow::build_sound(Pane &list)
{
    list.add_section("Volume");
    list.register_control(
        list.add_child<SliderButton>(SliderButton::Props {
            .key = "Master Volume",
            .getValue = [] { return cfg().masterVolume; },
            .setValue =
                [](int value) {
                    cfg().masterVolume = std::clamp(value, 0, 100);
                    cfg_save();
                    apply_volume();
                },
            .isModified = [] { return cfg().masterVolume != 100; },
            .min = 0,
            .max = 100,
            .step = 5,
            .suffix = "%",
            .defaultValue = 100,
        }),
        [](SettingDetails &details) {
            details.add_text("Adjusts the volume of all sounds in the game. Applies immediately.");
        });
    struct Share { const char *key; int Mp6LauncherConfig::*volume; const char *help; };
    for (const Share &share : {
             Share { "Music Volume", &Mp6LauncherConfig::musicVolume,
                     "Turn the music and fanfares down or up without changing the sound effects." },
             Share { "Effects Volume", &Mp6LauncherConfig::sfxVolume,
                     "Turn the sound effects and voices down or up without changing the music." } }) {
        list.register_control(
            list.add_child<SliderButton>(SliderButton::Props {
                .key = share.key,
                .getValue = [share] { return cfg().*share.volume; },
                .setValue =
                    [share](int value) {
                        cfg().*share.volume = std::clamp(value, 0, 100);
                        cfg_save();
                        apply_volume();
                    },
                .isModified = [share] { return cfg().*share.volume != 100; },
                .min = 0,
                .max = 100,
                .step = 5,
                .suffix = "%",
                .defaultValue = 100,
            }),
            [help = share.help](SettingDetails &details) {
                details.add_text(help);
            });
    }

    list.add_section("Options");
    config_bool_select(list,
        {
            .key = "More Sound Effects",
            .helpText = "Play up to 32 sound effects at once, as in the original game. Turn off to limit playback to 16 effects.",
            .getValue = [] { return cfg().sfxVoices >= 32; },
            .setValue = [](bool value) { cfg().sfxVoices = value ? 32 : 16; },
            .isDisabled = [] { return getenv("MP6_ENH_SFX_VOICES") != NULL; },
            .isModified = [] { return cfg().sfxVoices != enh_shipped().sfxVoices; },
        });

    config_bool_select(list,
        {
            .key = "Use Microphone",
            .helpText = "Play the Mic games with your own voice, like the GameCube Microphone. Hold the Mic button while you speak: "
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) || defined(MP6_SETTINGS_TOUCH_QA)
                        "the on-screen Mic button, or either stick click on a controller."
#else
                        "M on the keyboard, or either stick click on a controller."
#endif
                        " Your device's own speech recognition listens for the game's words."
                        "<br/><br/>Turn off to answer with the controller instead (the game's own no-Mic choices). Takes effect the next time the game checks for a Mic, for example on the file select or mode select screen.",
            .getValue = [] { return cfg().microphone != 0; },
            .setValue = [](bool value) { cfg().microphone = value ? 1 : 0; },
            .isDisabled = [] { return mp6_mic_env_override() != 0; },
            .isModified = [] { return cfg().microphone == 0; },
        });
}

void SettingsWindow::build_controls(Pane &list)
{
#if defined(__ANDROID__) || defined(MP6_SETTINGS_TOUCH_QA)
    list.add_section("On-screen Controller");
    config_bool_select(list, {
        .key = "Show Touch Controls",
        .helpText = "Play with a full GameCube controller on your screen. Turn off when using a Bluetooth or USB controller. The settings gear stays visible.",
        .getValue = [] { return cfg().touch.enabled != 0; },
        .setValue = [](bool value) { cfg().touch.enabled = value; },
        .isModified = [] { return !cfg().touch.enabled; },
    });
    list.register_control(list.add_child<SliderButton>(SliderButton::Props {
        .key = "Control Size",
        .getValue = [] { return cfg().touch.size; },
        .setValue = [](int value) { cfg().touch.size = std::clamp(value, 75, 150); cfg_save(); },
        .isModified = [] { return cfg().touch.size != 100; },
        .min = 75, .max = 150, .step = 5, .suffix = "%", .defaultValue = 100,
    }), [](SettingDetails &details) {
        details.add_text("Make buttons and sticks easier to reach. Applies immediately. Use Edit Layout to spread out larger controls.");
    });
    list.register_control(list.add_child<SliderButton>(SliderButton::Props {
        .key = "Control Opacity",
        .getValue = [] { return cfg().touch.opacity; },
        .setValue = [](int value) { cfg().touch.opacity = std::clamp(value, 20, 100); cfg_save(); },
        .isModified = [] { return cfg().touch.opacity != 55; },
        .min = 20, .max = 100, .step = 5, .suffix = "%", .defaultValue = 55,
    }), [](SettingDetails &details) {
        details.add_text("Lower values let you see more of the game through the controller. Pressed buttons light up immediately.");
    });
    config_bool_select(list, {
        .key = "Floating Sticks",
        .helpText = "Start each stick movement from where your thumb touches its area. Turn off to keep each stick centered in its ring.",
        .getValue = [] { return cfg().touch.floating != 0; },
        .setValue = [](bool value) { cfg().touch.floating = value; },
        .isModified = [] { return cfg().touch.floating != 0; },
    });
    list.add_section("Layout");
    if (mInGame) {
        list.register_control(list.add_button("Edit Layout").on_pressed([] {
            mp6_touch_pad_begin_edit();
        }), [](SettingDetails &details) {
            details.add_text("Drag each visible control to a comfortable position, then tap Save. Cancel keeps your previous layout. Controls will not press game buttons while you arrange them.");
        });
    } else {
        list.register_control(list.add_button("Edit Layout During Play"), [](SettingDetails &details) {
            details.add_text("Start the game, then open the Settings > Controls > Edit Layout to move controls over the game view.");
        });
    }
    auto &resetTouch = list.add_button("Reset Touch Controls");
    resetTouch.on_pressed([] {
        push_document(std::make_unique<Modal>(Modal::Props{
            .title = "Reset touch controls?",
            .bodyRml = "Restore the original buttons, positions, size and opacity?",
            .actions = {
                {"Cancel", [](Modal &modal) { modal.pop(); }},
                {"Reset", [](Modal &modal) {
                    cfg().touch = mp6_touch_defaults();
                    cfg_save();
                    modal.pop();
                }},
            },
        }));
    });
    list.register_control(resetTouch, [](SettingDetails &details) {
        details.add_text("Restore all buttons, their original positions, size and opacity. Other settings are unchanged.");
    });
    list.register_control(list.add_button("Using L and R"), [](SettingDetails &details) {
        details.add_text("Tap and hold L or R for a full trigger press. Release to let go.");
    });
    list.add_section("Visible Controls");
    for (int i = 0; i < MP6_TOUCH_COUNT; ++i) {
        config_bool_select(list, {
            .key = mp6_touch_name(i),
            .helpText = fmt::format("Show or hide {} on the screen. Hidden controls do not respond to touches.", escape(mp6_touch_name(i))),
            .getValue = [i] { return (cfg().touch.visible & (1u << i)) != 0; },
            .setValue = [i](bool value) { if(value) cfg().touch.visible |= 1u << i; else cfg().touch.visible &= ~(1u << i); },
            .isModified = [i] { return !(cfg().touch.visible & (1u << i)); },
        });
    }
#else
    // The keyboard layout is fixed (g_keyBinds and mp6_pump_keyboard_to_pad in
    // aurora_bridge.c); these rows show it and change nothing.
    struct Key { const char *group, *action, *keys, *help; };
    for (const Key &key : {
             Key { "Sticks and Pad", "Control Stick", "W A S D", "Move with W A S D or the arrow keys; hold Ctrl to tilt the stick halfway." },
             Key { nullptr, "C Stick", "I J K L", "The second stick, used by a few minigames." },
             Key { nullptr, "Control Pad", "Num 8 4 6 2", "The directional pad is on the number pad." },
             Key { nullptr, "L and R", "Q   E", "The shoulder buttons; in this menu they change chapters." },
             Key { "Buttons", "A Button", "Space", "Confirm and jump with Space or the left mouse button." },
             Key { nullptr, "B Button", "Shift", "Cancel and go back with Shift, Backspace or the right mouse button." },
             Key { nullptr, "X Button", "F", "Each minigame shows the buttons it needs before it starts." },
             Key { nullptr, "Y Button", "R", "Each minigame shows the buttons it needs before it starts." },
             Key { nullptr, "Z Button", "Z", "Each minigame shows the buttons it needs before it starts." },
             Key { "Other Keys", "Start", "Enter", "Pause the game with Enter." },
             Key { nullptr, "Mic Button", "M", "Hold M while you speak in Mic minigames." },
             Key { nullptr, "This Menu", "Esc", "Open or close this menu with Esc or F10; a controller works as soon as it connects." } }) {
        if (key.group) list.add_section(key.group);
        auto &row = list.add_select_button({
            .key = key.action,
            .getValue = [keys = key.keys] { return Rml::String { keys }; },
        });
        row.root()->SetAttribute("data-info", "");
        list.register_control(row, [help = key.help](SettingDetails &details) {
            details.add_text(help);
        });
    }
#endif


}

void SettingsWindow::build_game(Pane &list)
{
    list.add_section("Game Files");
    auto &selectGame = list.add_button("Select Game...");
    selectGame.set_disabled(mInGame);
    list.register_control(selectGame.on_pressed([this] {
        if (!mInGame) push(std::make_unique<ContentSetup>());
    }),
        [this](SettingDetails &details) {
            details.add_text("Choose your Mario Party 6 (USA) disc image or extracted game folder. "
                          "Your memory-card saves are kept separately.");
            if (mInGame) {
                details.add_rml("<br/>Close the game and use Select Game on the launch screen "
                             "to change the game files.");
            }
        });

#if !defined(__ANDROID__) && !defined(MP6_SETTINGS_TOUCH_QA)
    list.register_control(list.add_button("Open Save Folder").on_pressed([] {
        char url[1200];
        const char *dir = save_dir_abs();
        int written = snprintf(url, sizeof(url), "file:///%s", dir != nullptr ? dir : "");
        if (written < 0 || static_cast<size_t>(written) >= sizeof(url)) return;
        for (char *p = url; *p; p++) {
            if (*p == '\\') *p = '/';
        }
        if (!SDL_OpenURL(url)) {
            push_toast({ .type = "save-folder", .title = "Could Not Open Folder",
                .content = "Your saves are safe. Open the saves folder beside the game manually.",
                .duration = std::chrono::seconds(4) });
        }
    }), [](SettingDetails &details) {
        details.add_text("Open your memory-card saves to back them up. These saves keep "
                      "your progress between game updates; save states may not.");
    });
#endif
    if (mInGame) {
        list.add_section("Before You Load");
        list.register_control(list.add_button("Trusted files only"),
            [](SettingDetails &details) {
                details.add_rml("Save states let you resume an exact moment. Load only states you "
                             "created or received from someone you fully trust: unsafe files can "
                             "harm your device. States may stop working after a game update. "
                             "Keep using the game's normal memory-card saves too.");
            });

        for (int slot = 1; slot <= 5; ++slot) {
            char path[520];
            const bool pathValid = mp6_savestate_slot_file(slot, path, sizeof(path)) == 0;
            const Rml::String status = pathValid ? slot_status(path) : "invalid path";
            list.add_section(fmt::format("Slot {} \xE2\x80\x94 {}", slot, status));

            list.register_control(list.add_button(fmt::format("Save to Slot {}", slot)).on_pressed([slot] {
                char p[520];
                if (mp6_savestate_slot_file(slot, p, sizeof(p)) != 0) {
                    push_toast({ .type = "savestate", .title = "Save State",
                        .content = "Savestate path is too long.",
                        .duration = std::chrono::seconds(4) });
                    return;
                }
                mp6_savestate_request_save_path(p);
            }),
                [slot](SettingDetails &details) {
                    details.add_rml(fmt::format("Save this moment to slot {}. Replaces the previous state "
                                             "in this slot, but does not change your memory-card saves. "
                                             "Saving may briefly pause the game.", slot));
                });

            list.register_control(list.add_button(fmt::format("Load Slot {}", slot)).on_pressed([slot] {
                char p[520];
                if (mp6_savestate_slot_file(slot, p, sizeof(p)) != 0) {
                    push_toast({ .type = "savestate", .title = "Load State",
                        .content = "Savestate path is too long.",
                        .duration = std::chrono::seconds(4) });
                    return;
                }
                const int probe = mp6_savestate_probe(p);
                if (probe == MP6_SAVESTATE_ERR_IO) {
                    push_toast({ .type = "savestate", .title = "Load State",
                        .content = fmt::format("Slot {} is empty.", slot),
                        .duration = std::chrono::seconds(4) });
                    return;
                }
                if (probe == MP6_SAVESTATE_ERR_BINARY_MISMATCH) {
                    push_toast({ .type = "savestate", .title = "Load State",
                        .content = fmt::format("Slot {} is from another version and cannot be loaded.", slot),
                        .duration = std::chrono::seconds(4) });
                    return;
                }
                mp6_savestate_request_load_path(p);
            }),
                [slot, status](SettingDetails &details) {
                    Rml::String text = fmt::format("Resume the moment saved in slot {}. Progress made "
                                                   "since that state will be lost.", slot);
                    if (status == "empty") {
                        text += "<br/><br/>This slot is empty.";
                    }
                    else if (status == "from another version") {
                        text += "<br/><br/>This state is from another version and cannot be loaded. "
                                "Use your normal memory-card save instead.";
                    }
                    details.add_rml(text);
                });
        }

        list.add_section("Quick Save");
        list.register_control(list.add_button(
#if defined(__ANDROID__) || defined(MP6_SETTINGS_TOUCH_QA)
            "Quick Save"
#else
            "Quick Save (F5)"
#endif
        ).on_pressed([] {
            mp6_savestate_request_save();
        }),
            [](SettingDetails &details) {
                details.add_text("Save this moment to the quick-save slot, replacing its previous state.");
            });
        list.register_control(list.add_button(
#if defined(__ANDROID__) || defined(MP6_SETTINGS_TOUCH_QA)
            "Quick Load"
#else
            "Quick Load (F8)"
#endif
        ).on_pressed([] {
            mp6_savestate_request_load();
        }),
            [](SettingDetails &details) {
                details.add_text("Resume your quick save. Progress made since that state will be lost.");
            });
    }
}

void SettingsWindow::build_extras(Pane &list)
{
    list.add_section("Party Helpers");

    config_bool_select(list,
        {
            .key = "Fast Forward",
            .helpText = "Speed up the entire game as fast as your device allows. This changes gameplay speed, not just FPS, and can make play difficult.<br/><br/>For smoother motion at normal speed, use Unlocked FPS in Picture instead. Turn off to return to normal speed.",
            .getValue = [] { return cfg().tickHz == 0.0; },
            .setValue = [](bool value) {
                cfg().tickHz = value ? 0.0 : 60.0;
                mp6_tick_rate_refresh();
            },
            .isDisabled = [] { return getenv("MP6_TICK_HZ") != NULL; },
            .isModified = [] { return cfg().tickHz != 60.0; },
        });

    list.register_control(list.add_select_button({
                                  .key = "Quick Party",
                                  .getValue = [] {
                                      const int speed = cfg().quickPlay;
                                      return Rml::String { speed > MP6_QUICK_PLAY_OFF ? fmt::format("{}x", speed) : "Off" };
                                  },
                                  .isDisabled = [] { return mp6_quick_play_env_override() != 0; },
                                  .isModified = [] { return cfg().quickPlay != MP6_QUICK_PLAY_OFF; },
                              }),
        [](SettingDetails &details) {
            for (int speed = MP6_QUICK_PLAY_OFF; speed <= MP6_QUICK_PLAY_MAX; speed++) {
                details.add_choice({
                    .text = speed > MP6_QUICK_PLAY_OFF ? fmt::format("{}x", speed) : "Off",
                    .isSelected = [speed] { return cfg().quickPlay == speed; },
                    .isDefault = speed == MP6_QUICK_PLAY_OFF,
                    .apply = [speed] {
                        cfg().quickPlay = speed;
                        cfg_save();
                    },
                });
            }
            details.add_rml("<br/>Speed up board play: walking, camera moves, animations, event pauses "
                         "and CPU turns run at the chosen speed. Minigames, their instructions "
                         "and menus stay at normal speed, and the game slows back down whenever "
                         "it waits for you to choose, hit a block or stop a roulette."
                         "<br/><br/>Text appears instantly and lines that need no answer move on "
                         "by themselves. Questions still wait for you. The game also starts "
                         "straight at save-file selection, skipping the intro."
                         "<br/><br/>Works the same on any screen or device. Applies right away.");
        });

    config_bool_select(list,
        {
            .key = "Free Camera",
            .helpText = "Explore the scene with a freely moving camera while the game keeps running.<br/><br/>"
#if defined(__ANDROID__) || defined(MP6_SETTINGS_TOUCH_QA)
                        "Drag with one finger to look, drag with two to move, and pinch to move closer or farther away."
#else
                        "W/A/S/D to move, Q/E for down/up. Hold the right mouse button to look. Scroll to move closer or farther away; Shift moves faster and Ctrl slower. A controller's right stick also looks around."
#endif
                        "<br/><br/>Turn off to return to the game's camera. Always starts off when you launch the game.",
            .getValue = [] { return mp6_freecam_enabled() != 0; },
            .setValue = [](bool value) { mp6_freecam_set_enabled(value ? 1 : 0); },
            .isDisabled = [this] { return !mInGame; },
            .isModified = [] { return mp6_freecam_enabled() != 0; },
        });

    config_bool_select(list,
        {
            .key = "Unlock All",
            .helpText = "Play every board, character, minigame and Star Bank extra without unlocking them first. Star Bank stars are not changed.<br/><br/>Your save keeps its own progress: turn this off to return to what you have unlocked yourself. Unlocks earned while this is on are not recorded.<br/><br/>Menus that are already open update when you next enter them.",
            .getValue = [] { return cfg().unlockAll != 0; },
            .setValue = [](bool value) { cfg().unlockAll = value ? 1 : 0; },
            .isDisabled = [] { return mp6_unlock_all_env_override() != 0; },
            .isModified = [] { return cfg().unlockAll != 0; },
        });

    list.add_section("System");
    list.register_control(list.add_button("About this port"), [](SettingDetails &details) {

        details.add_text(fmt::format("Version {}", port_version()));
        details.add_rml("Starlit Party is an in-progress native port of Mario Party 6 for computers, Android and the web. "
                     "<br/><br/>"
                     "Menu design and framework: TwilitRealm / Mario Party R&amp;D (Partyboard). "
                     "Built with the Mario Party 6 decompilation and Aurora.<br/><br/>"
                     "Upscaling by NVIDIA DLSS, Intel XeSS and AMD FidelityFX Super Resolution. "
                     "NVIDIA, DLSS, Intel, XeSS, AMD and FidelityFX are trademarks of their owners.<br/><br/>"
                     "2D art upscaling uses Hyllian's xBR algorithm.<br/><br/>"
                     "Requires game files from your own copy of Mario Party 6 (USA). "
                     "No Nintendo game assets are included.");
    });
}


} // namespace mp6::ui
