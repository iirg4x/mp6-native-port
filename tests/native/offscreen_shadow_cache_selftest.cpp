#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cassert>
#include <cstdlib>
#include <vector>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>

/* Minimal WebGPU/resource stubs. The production cache is included below by
 * the Python harness after it has replayed the pinned Aurora patch queue. */
struct TextureHandle {
    std::shared_ptr<uint32_t> value;

    TextureHandle() = default;
    explicit TextureHandle(uint32_t id) : value(std::make_shared<uint32_t>(id)) {}
    explicit operator bool() const { return value != nullptr; }
    TextureHandle CreateView() const { return *this; }
    uint32_t Get() const { return value ? *value : 0; }
};

namespace wgpu {
enum class TextureDimension { e2D };
struct TextureFormat { enum { R8Unorm=3, BGRA8Unorm=1, RGBA8Unorm=4 }; };
enum class TextureUsage : uint32_t {
    None = 0,
    RenderAttachment = 1u << 0,
    TextureBinding = 1u << 1,
    CopySrc = 1u << 2,
    CopyDst = 1u << 3,
};

constexpr TextureUsage operator|(TextureUsage lhs, TextureUsage rhs)
{
    return static_cast<TextureUsage>(static_cast<uint32_t>(lhs) | static_cast<uint32_t>(rhs));
}

struct Extent3D {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depthOrArrayLayers = 1;
};

struct TextureDescriptor {
    const char *label = nullptr;
    TextureUsage usage = TextureUsage::RenderAttachment;
    TextureDimension dimension = TextureDimension::e2D;
    Extent3D size{};
    int format = 0;
    uint32_t mipLevelCount = 1;
    uint32_t sampleCount = 1;
};
} // namespace wgpu

struct DeviceStub {
    uint32_t textureCreations = 0;

    TextureHandle CreateTexture(const wgpu::TextureDescriptor *)
    {
        return TextureHandle(++textureCreations);
    }
} g_device;

namespace webgpu {
struct TextureWithSampler {
    TextureHandle texture;
    TextureHandle view;
    wgpu::Extent3D size{};
    int format = 0;
};

struct GraphicsConfigStub {
    struct {
        int format = 1;
    } surfaceConfiguration;
    int depthFormat = 2;
} g_graphicsConfig;
} // namespace webgpu

/* The real source uses absl::flat_hash_map. This deterministic test adapter
 * keeps the extracted production declarations/function body unchanged while
 * supplying the key hash needed by std::unordered_map. */
namespace absl {
template <typename Key>
struct FlatHash {
    size_t operator()(const Key &key) const noexcept
    {
        return (static_cast<size_t>(key.width) << 32) ^ static_cast<size_t>(key.height);
    }
};

template <> struct FlatHash<uint64_t> : std::hash<uint64_t> {};
template <typename Key, typename Value>
using flat_hash_map = std::unordered_map<Key, Value, FlatHash<Key>>;
} // namespace absl

using WGPUTexture = uint32_t;
using PipelineRef = uint64_t;
enum { GX_BM_NONE, GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_CTF_R8 };
enum class CommandType { Draw, Other, SetViewport };
enum class ShaderType { GX, Clear };
namespace gx {
struct PipelineConfig {
    int msaaSamples=1;
    bool depthCompare=false, colorUpdate=true;
    struct { bool motionVectors=false, materialMode=false, perPixelLighting=false; } shaderConfig;
    uint32_t dstAlpha=UINT32_MAX;
    int blendMode=GX_BM_BLEND, blendFacSrc=GX_BL_SRCALPHA, blendFacDst=GX_BL_INVSRCALPHA;
    bool shadowMask=false;
};
struct ShaderInfo {};
struct CertifiedPositionBounds { std::array<float,3> min{}, max{}; unsigned count=0; };
}
struct Target {
    bool generatedMips=true;
    int format=wgpu::TextureFormat::R8Unorm;
    wgpu::Extent3D size{1920,1920,1};
    TextureHandle texture{301}, attachmentTextureView{302};
};
struct Viewport { float left=0, top=0, width=0, height=0; };
struct ClipRect { int x=0, y=0, width=0, height=0; bool operator==(const ClipRect&) const=default; };
struct FrameStream { std::array<float,29> data{}; };
struct Packet { FrameStream uniforms; };
static Packet& current_frame_packet() { static Packet packet; return packet; }
static uint8_t* frame_stream_data(FrameStream& stream, uint32_t offset, uint32_t size) noexcept {
    if (offset + size > sizeof(stream.data)) return nullptr;
    return reinterpret_cast<uint8_t*>(stream.data.data()) + offset;
}
static bool gx_position_cull_enabled() { return true; }
struct ShadowDraw {
    PipelineRef pipeline{};
    bool clipRejected=false;
    uint32_t clipMatrixOffset=4;
    struct { uint32_t offset=0,size=116; } uniformRange;
    gx::CertifiedPositionBounds positionBounds{{-1,-1,0},{1,1,0},2};
};
struct Command {
    CommandType type=CommandType::Draw;
    struct { struct { ShaderType type=ShaderType::GX; ShadowDraw gx; } draw; Viewport setViewport; } data;
};
struct RenderPass {
    bool independentCopy=true, deferredOffscreen=true, directShadow=false;
    std::shared_ptr<Target> resolveTarget=std::make_shared<Target>();
    ClipRect resolveRect{0,0,1920,1920},filterArea{};
    float resolveSoften=0;
    struct { float red=0; float x() const {return red;} } clearColorValue;
    int resolveFormat=GX_CTF_R8, msaaSamples=1;
    bool clearColor=true, clearDepth=true, hasDepth=true, depthTested=false, depthWritten=false;
    bool hasStencil=false, customDraws=false, captureDepthSnapshot=false, snapshotColorDst=false;
    bool snapshotDepthDst=false, outputSnapshot=false, resolveView=false, colorSnapshotTarget=false, discardable=false;
    wgpu::Extent3D targetSize{1920,1920,1};
    TextureHandle colorView, copySourceView, copySourceTexture, depthStencilView, copySourceDepthView;
    std::vector<Command> commands;
};
static bool g_inOffscreen = true;
static unsigned lookups = 0;
PipelineRef find_gx_pipeline(const gx::PipelineConfig& config, gx::ShaderInfo&, bool& uber) {
    ++lookups;
    return (config.shadowMask?100:200)+unsigned(uber);
}
PipelineRef find_gx_masked_pipeline(const gx::PipelineConfig& config, bool uber) {
    assert(!config.shadowMask);
    return 200+unsigned(uber);
}
#include "offscreen_shadow_cache.inc"

// Exercise the production consecutive-draw memo as the same configuration
// moves between an EFB, two candidate passes and a late RGBA fallback.
namespace gfx {
using ::PipelineRef;
using ::find_gx_pipeline;
using ::gx_mask_pass_id;
using ::offscreen_gx_pipeline;
static uint64_t generation = 1;
uint64_t gx_ready_pipeline_generation() { return generation; }
}
namespace gx {
static struct { uint64_t serial = 1; } sConfigMemo;
static bool draw_pipeline_verify() { return false; }
static void verify_draw_pipeline(const PipelineConfig&, PipelineRef, const ShaderInfo&) { assert(false); }
#include "draw_pipeline.inc"
}
static void memo_tests() {
    gx::ShaderInfo info;
    bool uber = false;
    const auto draw = [&](bool opaque = false) { return gx::find_draw_pipeline({},info,uber,opaque); };
    g_inOffscreen = false;
    const auto start = lookups;
    assert(draw()==200 && draw()==200 && lookups==start+1);
    ++gfx::generation;
    assert(draw()==200 && lookups==start+2);
    // Changing only the bound image must invalidate the alpha variant.
    assert(draw(true)==200 && draw(true)==200 && lookups==start+3);
    assert(draw()==200 && lookups==start+4);
    g_inOffscreen = true;
    for(int kind=0;kind<2;++kind) {
        RenderPass pass;
        assert(begin_shadow_candidate());
        const auto before = lookups;
        for(int i=0;i<3;++i) {
            Command cmd;
            cmd.data.draw.gx.pipeline = draw();
            assert(cmd.data.draw.gx.pipeline==100 && lookups==before+1);
            pass.commands.push_back(cmd);
        }
        assert(g_shadowPass.pipelines.size()==1);
        pass.customDraws = kind!=0;
        materialize_offscreen(pass);
        for(const auto& cmd:pass.commands) assert(cmd.data.draw.gx.pipeline==(kind ? 200u : 100u));
    }
    assert(gx_mask_pass_id()==0 && draw()==200);
    ++gx::sConfigMemo.serial;
    uber = true;
    assert(draw()==201);
    uber = false;
    assert(draw()==200); // Never reuse an ubershader after specialization.
}

static RenderPass shadow() {
    RenderPass pass;
    assert(begin_shadow_candidate());
    for (bool uber : {false,true}) {
        gx::ShaderInfo info;
        Command command;
        command.data.draw.gx.pipeline=offscreen_gx_pipeline({},info,uber);
        assert(command.data.draw.gx.pipeline==100+unsigned(uber));
        pass.commands.push_back(command);
    }
    return pass;
}

static void shadow_tests() {
    clear_offscreen_cache();
    g_device.textureCreations=0;
    webgpu::g_graphicsConfig.surfaceConfiguration.format=wgpu::TextureFormat::RGBA8Unorm;
    auto pass=shadow();
    materialize_offscreen(pass);
    assert(pass.directShadow && !pass.hasDepth && !pass.clearDepth && !pass.deferredOffscreen);
    assert(pass.colorView.Get()==302 && !pass.copySourceView && !pass.copySourceTexture);
    assert(g_device.textureCreations==0);

    auto region=shadow();
    Command vp;
    vp.type=CommandType::SetViewport;
    vp.data.setViewport={0,0,1920,1920};
    region.commands.insert(region.commands.begin(),vp);
    auto* m=current_frame_packet().uniforms.data.data()+1;
    m[0]=m[5]=m[16]=m[21]=m[26]=1;
    m[14]=-1;
    m[27]=-10;
    const auto sharp=shadow_filter_area(region);
    assert(sharp.width >= 204 && sharp.width < 210 && sharp.height==sharp.width);
    region.resolveSoften=8;
    assert(shadow_filter_area(region).width==sharp.width+16);
    region.resolveTarget->size={960,960,1};
    assert(shadow_filter_area(region).width < sharp.width);
    region.commands.back().data.draw.gx.clipMatrixOffset=0;
    assert(!shadow_filter_area(region).width);
    region.commands.back().data.draw.gx.clipRejected=true;
    assert(shadow_filter_area(region).width);
    region.clearColorValue.red=1;
    assert(!shadow_filter_area(region).width);
    region.clearColorValue.red=0;
    region.commands.front().data.setViewport.left=1;
    assert(!shadow_filter_area(region).width);
    region.commands.clear();
    assert(shadow_filter_area(region).width==1);

    // A partial copy, supersampling, RGBA emulation or reading the old map
    // keeps the original conversion pass, using only a red scratch target.
    for(int kind=0;kind<4;++kind) {
        pass=shadow();
        if(kind==0) pass.resolveRect.x=1;
        if(kind==1) pass.resolveTarget->size.width=960;
        if(kind==2) pass.resolveTarget->format=wgpu::TextureFormat::RGBA8Unorm;
        if(kind==3) note_offscreen_input(pass.resolveTarget->texture.Get());
        materialize_offscreen(pass);
        assert(!pass.directShadow && !pass.hasDepth && pass.colorView && pass.copySourceView && pass.copySourceTexture);
        assert(pass.colorView.Get()==1 && g_device.textureCreations==1);
    }

    // A late hook can change the attachment contract. Earlier draws need
    // ordinary attachments with the *same* uniform layout (specialized/uber).
    for(int kind=0;kind<12;++kind) {
        pass=shadow();
        switch(kind) {
        case 0: pass.independentCopy=false; break;
        case 1: pass.depthTested=true; break;
        case 2: pass.depthWritten=true; break;
        case 3: pass.snapshotColorDst=true; break;
        case 4: pass.snapshotDepthDst=true; break;
        case 5: pass.customDraws=true; break;
        case 6: pass.captureDepthSnapshot=true; break;
        case 7: pass.clearColor=false; break;
        case 8: pass.clearDepth=false; break;
        case 9: pass.resolveFormat=42; break;
        case 10: pass.commands.push_back({}); pass.commands.back().data.draw.type=ShaderType::Clear; break;
        case 11: pass.commands.push_back({}); pass.commands.back().data.draw.gx.pipeline=123; break;
        }
        materialize_offscreen(pass);
        assert(!pass.directShadow && pass.hasDepth && pass.colorView && pass.depthStencilView);
        assert(pass.copySourceDepthView.Get()==pass.depthStencilView.Get() && g_device.textureCreations==3);
        assert(pass.commands[0].data.draw.gx.pipeline==200 && pass.commands[1].data.draw.gx.pipeline==201);
        if(kind==11) assert(pass.commands.back().data.draw.gx.pipeline==123);
    }
    for(int kind=0;kind<8;++kind) {
        gx::PipelineConfig cfg;
        switch(kind) {
        case 0: cfg.depthCompare=true; break;
        case 1: cfg.colorUpdate=false; break;
        case 2: cfg.shaderConfig.motionVectors=true; break;
        case 3: cfg.shaderConfig.materialMode=true; break;
        case 4: cfg.blendFacDst=77; break;
        case 5: cfg.blendFacSrc=52; break;
        case 6: cfg.dstAlpha=128; break;
        case 7: cfg.msaaSamples=4; break;
        }
        assert(!shadow_draw_supported(cfg));
    }
    pass=shadow();
    pass.discardable=true;
    materialize_offscreen(pass);
    assert(!pass.colorView && !pass.depthStencilView && g_device.textureCreations==3);
    webgpu::g_graphicsConfig.surfaceConfiguration.format=77;
    assert(!begin_shadow_candidate());
}

int main()
{
    constexpr uint32_t A = 7680;
    constexpr uint32_t B = 6144;
    constexpr uint32_t C = 4096;

    assert(MP6_OFFSCREEN_CACHE_MAX == 2);
    assert(g_offscreenCache.empty());
    assert(g_device.textureCreations == 0);

    /* m632 alternates two native shadow sizes every tick. A hundred requests
     * must retain exactly two color/depth pairs, not allocate per tick. */
    for (int tick = 0; tick < 100; ++tick) {
        (void)get_offscreen_textures((tick & 1) == 0 ? A : B,
                                     (tick & 1) == 0 ? A : B);
    }
    assert(g_offscreenCache.size() == 2);
    assert(g_device.textureCreations == 4);

    /* Make A the LRU, then insert C. The bounded cache evicts only A, and B
     * remains a hit. */
    (void)get_offscreen_textures(A, A);
    (void)get_offscreen_textures(B, B);
    (void)get_offscreen_textures(C, C);
    assert(g_offscreenCache.size() == 2);
    assert(g_device.textureCreations == 6);
    (void)get_offscreen_textures(B, B);
    assert(g_device.textureCreations == 6);
    (void)get_offscreen_textures(A, A);
    assert(g_device.textureCreations == 8);

    /* Explicit shadow teardown retires every cached pair. The next request
     * recreates the pair instead of retaining a stale full-resolution target. */
    clear_offscreen_cache();
    assert(g_offscreenCache.empty());
    (void)get_offscreen_textures(A, A);
    assert(g_offscreenCache.size() == 1);
    assert(g_device.textureCreations == 10);

    shadow_tests();
    webgpu::g_graphicsConfig.surfaceConfiguration.format=wgpu::TextureFormat::RGBA8Unorm;
    memo_tests();
    return 0;
}
