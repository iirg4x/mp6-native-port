#include <cassert>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <unordered_set>
#include <vector>
namespace gx {
constexpr unsigned GXPipelineConfigVersion = 14;
struct PipelineConfig {
    int msaaSamples;
    bool shadowMask;
    struct {
        int materialMode;
        bool motionVectors;
        unsigned waterProfile = 0;
        int materialTag254 = 0, materialUnitStage0 = 0, materialSkipFirst = 0, materialSkipCount = 0;
    } shaderConfig;
    unsigned version = GXPipelineConfigVersion;
    unsigned sampleMask = 0;
};
static PipelineConfig uber_pipeline_config(PipelineConfig c) {
    assert(!c.shaderConfig.waterProfile);
    c.shaderConfig.materialMode = !!c.shaderConfig.materialMode;
    return c;
}
static void apply_lighting_variant(auto& shader) { assert(shader.waterProfile); }
constexpr int create_pipeline = 1, create_uber_pipeline = 2;
}
static void set_motion_vectors(gx::PipelineConfig& config, bool motion) {
    config.shaderConfig.motionVectors = motion;
}
#include "variants.inc"

namespace absl { template<class T> using flat_hash_set = std::unordered_set<T>; }
namespace webgpu { static struct { uint32_t msaaSamples; } g_graphicsConfig{1}; }
namespace upscale { static bool motion_expected() { return true; } }
enum class ShaderType { GX, GXUber, Clear };
enum class PipelinePriority { Normal };
enum class Prewarm { Shared };
using HashType = unsigned;
using PipelineRef = unsigned;
static constexpr unsigned SceneFirstFrames = 30;
static constexpr bool PrepareDesktopPipelines = true;
static struct { bool enabled = true; bool load() const { return enabled; } } g_warmupMaterial;
static std::mutex g_pipelineMutex;
static std::unordered_set<PipelineRef> g_pipelines;
static std::vector<PipelineRef> queued;
static PipelineRef xxh3_hash(const gx::PipelineConfig& c, HashType type) {
    const auto& v = c.shaderConfig;
    return (type << 16) | (v.waterProfile << 4) | (v.materialMode << 1) | v.motionVectors;
}
static void find_pipeline_impl(ShaderType type, const gx::PipelineConfig& c, int factory,
                               PipelinePriority, uint32_t, std::nullptr_t, Prewarm) {
    assert(c.msaaSamples == 1);
    assert(factory == (c.shaderConfig.waterProfile ? gx::create_pipeline : gx::create_uber_pipeline));
    queued.push_back(xxh3_hash(c, static_cast<HashType>(type)));
}
#include "layouts.inc"

static void test_layouts() {
    auto row = [](unsigned water, unsigned firstUse) {
        gx::PipelineConfig c{4, false, {0, false, water}};
        SceneRow r{ShaderType::GX, c.version, std::vector<uint8_t>(sizeof(c)), true, firstUse};
        std::memcpy(r.config.data(), &c, sizeof(c));
        return r;
    };
    auto malformed = row(2, 0);
    malformed.config.pop_back();
    auto clear = row(4, 1);
    clear.type = ShaderType::Clear;
    const std::vector<SceneRow> rows{malformed, clear, row(0, 1), row(0, 2), row(9, 2), row(12, 30)};
    restore_scene_layouts(rows, nullptr);
    assert(queued.size() == 8); // four ordinary and four water, no late draws
    g_pipelines.insert(queued[0]);
    queued.clear();
    std::vector<PipelineRef> critical;
    restore_scene_layouts(rows, &critical);
    assert(queued.size() == 11 && critical.size() == 7);
    for (size_t i = 0; i < critical.size(); ++i) assert(critical[i] == queued[i]);
#ifdef _WIN32
    gx::PipelineConfig water{1, false, {2, true, 9, 1, 1, 5, 2}};
    remap_main_target(water, 1, false);
    const auto& s = water.shaderConfig;
    assert(s.waterProfile == 9 && s.motionVectors && !s.materialMode && !s.materialTag254);
    assert(!s.materialUnitStage0 && !s.materialSkipFirst && !s.materialSkipCount);
#endif
}

int main() {
    test_layouts();
    for (bool motion : {false, true})
        for (bool material : {false, true})
            for (int samples : {1, 4})
                for (bool shadow : {false, true})
                    for (int mode : {0, 1, 2, 3}) {
                        gx::PipelineConfig config{samples, shadow, {mode, true}};
                        unsigned found = 0;
                        main_target_variants(config, motion, material, [&](const gx::PipelineConfig& v) {
                            const auto& s = v.shaderConfig;
                            const unsigned bit = 1u << (s.materialMode + 4 * s.motionVectors);
                            assert(!(found & bit));
                            found |= bit;
                        });
                        unsigned expected = 1u << mode;
                        if (material && !shadow && !mode && samples == 1) expected |= 2;
                        if (motion) expected |= expected << 4;
                        assert(found == expected && config.shaderConfig.materialMode == mode);
                    }
}
