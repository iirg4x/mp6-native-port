/* Real launcher config parser/writer, with a filesystem shim and no upscaler. */
#include "../../src/gx/ui/launcher_state.hpp"
#include "mp6_json.h"
#include "mp6_path.h"
#include "mp6_enhancements.h"
#include "mp6_mods.h"
#include "mp6_gpu_boost.h"
#include <cassert>
#include <cmath>
#include <fstream>
#include <sstream>
static Mp6LauncherConfig g_cfg;
static char g_configPath[1024];
static FILE *mp6_fopen_utf8(const char *path, const char *mode) { return fopen(path, mode); }
static int mp6_replace_utf8(const char *from, const char *to) { return rename(from, to); }
static int mp6_remove_utf8(const char *path) { return remove(path); }
enum { AURORA_UPSCALER_DLSS, AURORA_UPSCALER_XESS, AURORA_UPSCALER_FSR };
static uint32_t aurora_upscalers_supported() { return 0; }
#include "touch_config_subject.inc"

static void check_presets(const char *path)
{
    using namespace mp6::ui;
    for (int tier = MP6_ENH_PRESET_VANILLA; tier <= MP6_ENH_PRESET_MODERN_PLUS; ++tier) {
        mp6_launcher_defaults();
        enh_preset_apply(tier);
        assert(enh_preset_current() == tier && g_cfg.sfxVoices == 32);
        if (tier == MP6_ENH_PRESET_MODERN_PLUS)
            assert(g_cfg.shadowQuality == (MP6_ENH_MOBILE_PRESETS ? 8 : 16));
        const auto expected = g_cfg;
        snprintf(g_configPath, sizeof(g_configPath), "%s.preset%d", path, tier);
        mp6_launcher_config_save();
        std::ifstream file(g_configPath);
        std::stringstream text;
        text << file.rdbuf();
        mp6_launcher_defaults();
        assert(mp6_launcher_parse_config(text.str().c_str()));
        assert(g_cfg.shadowQuality == expected.shadowQuality && g_cfg.shadowSoft == expected.shadowSoft);
        assert(enh_preset_current() == tier);
        assert(g_cfg.perPixelLighting == expected.perPixelLighting &&
               g_cfg.anisotropy == expected.anisotropy && g_cfg.textureUpscale == expected.textureUpscale);
    }
    // A user who changes the sound limit after choosing a preset has a Custom config.
    // The saved shadow setting must survive that change, regardless of the label.
    assert(mp6_launcher_parse_config(R"({"enhancements.sfx_voices":16,"enhancements.preset":"Modern+"})"));
    assert(g_cfg.sfxVoices == 16 && enh_preset_current() == MP6_ENH_PRESET_CUSTOM);
    assert(mp6_launcher_parse_config(R"({"enhancements.preset":"Custom","enhancements.shadow_quality":8})"));
    assert(g_cfg.shadowQuality == (MP6_ENH_MOBILE_PRESETS ? 8 : 4));
    assert(mp6_launcher_parse_config(R"({"video.shadow_quality":2})") && g_cfg.shadowQuality == 4);
    assert(mp6_launcher_parse_config(R"({"video.shadow_quality":16,"enhancements.shadow_quality":4})"));
    assert(g_cfg.shadowQuality == 4 && g_cfg.sfxVoices == 16);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    check_presets(argv[1]);
    snprintf(g_configPath, sizeof(g_configPath), "%s", argv[1]);
    mp6_launcher_defaults();
    assert(!g_cfg.showFps);
    assert(mp6_launcher_parse_config("{\"video.show_fps\":true,\"video.gpu_boost_test\":3,"
                                     "\"video.bloom_chain_test\":2}"));
    assert(g_cfg.showFps);
    assert(!g_cfg.gpuBoost && !g_cfg.bloomChain);
    mp6_launcher_defaults();
    assert(g_cfg.ambientOcclusion == 0); // upgrades never silently enable AO
    assert(mp6_launcher_parse_config("{\"enhancements.ambient_occlusion\":2,\"enhancements.preset\":\"modern\"}"));
    assert(g_cfg.ambientOcclusion == 2);
    auto aoValues = mp6_launcher_enh_values_of(g_cfg);
    assert(mp6_enh_preset_derive(&aoValues) == MP6_ENH_PRESET_CUSTOM);
    assert(!mp6_launcher_parse_config("{\"enhancements.ambient_occlusion\":0,\"enhancements.ambient_occlusion\":1}"));
    assert(g_cfg.ambientOcclusion == 2); // duplicate key cannot partially apply
    assert(mp6_launcher_parse_config("{\"enhancements.ambient_occlusion\":1e100}"));
    assert(g_cfg.ambientOcclusion == 0);
    assert(mp6_launcher_parse_config("{\"enhancements.ambient_occlusion\":1}"));
    assert(mp6_launcher_parse_config("{\"audio.master_volume\":75}"));
    assert(g_cfg.gpuBoost == 0); // GPU Boost Test: off unless chosen
    assert(mp6_launcher_parse_config("{\"video.gpu_boost_test\":9}") && g_cfg.gpuBoost == 0);
    assert(mp6_launcher_parse_config("{\"video.gpu_boost_test\":2.5}") && g_cfg.gpuBoost == 0);
    constexpr int expectedBoost = 0;
    assert(mp6_launcher_parse_config("{\"video.gpu_boost_test\":3}") && g_cfg.gpuBoost == expectedBoost);
    assert(mp6_gpu_boost_parse("") == 0 && mp6_gpu_boost_parse("0") == 0 && mp6_gpu_boost_parse("x") == 0);
    assert(mp6_gpu_boost_parse("A") == MP6_GPU_BOOST_SESSION && mp6_gpu_boost_parse("c") == mp6_gpu_boost_preset_mask(3));
    assert(mp6_gpu_boost_parse("0x3") == 3 && mp6_gpu_boost_parse("511") == MP6_GPU_BOOST_ALL);
    assert(mp6_gpu_boost_parse("session,notify+auto") ==
           (MP6_GPU_BOOST_SESSION | MP6_GPU_BOOST_NOTIFY | MP6_GPU_BOOST_AUTO_GPU_TIMING));
    assert(mp6_gpu_boost_preset_mask(0) == 0 && mp6_gpu_boost_preset_mask(8) == 0 &&
           mp6_gpu_boost_preset_mask(7) == MP6_GPU_BOOST_ALL);
    assert(g_cfg.masterVolume == 75 && g_cfg.touch.enabled && g_cfg.touch.size == 100 &&
           g_cfg.touch.opacity == 55);
    assert(mp6_launcher_parse_config(
        "{\"touch.enabled\":false,\"touch.size\":125,\"touch.opacity\":35,\"touch.floating\":true}"));
    assert(!g_cfg.touch.enabled && g_cfg.touch.size == 125 && g_cfg.touch.opacity == 35 &&
           g_cfg.touch.floating);
    auto before = g_cfg.touch;
    assert(!mp6_launcher_parse_config("{\"touch.size\":100,\"touch.size\":75}"));
    assert(!memcmp(&before, &g_cfg.touch, sizeof(before)));
    assert(!mp6_launcher_parse_config("{\"touch.opacity\":50,broken}"));
    assert(!memcmp(&before, &g_cfg.touch, sizeof(before)));
    assert(mp6_launcher_parse_config("{\"touch.layout\":\"1;99999999999999999;\"}"));
    assert(!memcmp(&before, &g_cfg.touch, sizeof(before)));
    assert(mp6_launcher_parse_config("{\"touch.size\":1e100,\"touch.opacity\":-9}"));
    assert(g_cfg.touch.size == 100 && g_cfg.touch.opacity == 55);
    g_cfg.touch = before;
    g_cfg.sfxVoices = 16; // an existing reduced limit survives a settings edit
    g_cfg.touch.visible &= ~(1u << MP6_TOUCH_B);
    g_cfg.touch.x[MP6_TOUCH_STICK] = 1234;
    g_cfg.touch.y[MP6_TOUCH_STICK] = 5678;
    assert(mp6_launcher_parse_config("{\"video.show_fps\":true}"));
    before = g_cfg.touch;
    mp6_launcher_config_save();
    std::ifstream file(g_configPath);
    std::stringstream text;
    text << file.rdbuf();
    assert(!text.str().empty());
    assert(text.str().find("video.gpu_boost_test") == std::string::npos);
    assert(text.str().find("video.bloom_chain_test") == std::string::npos);
    mp6_launcher_defaults();
    assert(mp6_launcher_parse_config(text.str().c_str()));
    assert(!memcmp(&before, &g_cfg.touch, sizeof(before)) && g_cfg.masterVolume == 75);
    assert(g_cfg.ambientOcclusion == 1);
    assert(g_cfg.showFps && g_cfg.gpuBoost == expectedBoost);
    assert(g_cfg.sfxVoices == 16);
    puts("PASS: old configs, strict touch keys, bounds, atomic parse and save/load round-trip");
}
