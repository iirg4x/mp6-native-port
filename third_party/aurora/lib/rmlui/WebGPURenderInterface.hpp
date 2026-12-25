#pragma once

#include <unordered_set>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include <webgpu/webgpu_cpp.h>

#include "../gfx/clear.hpp"
#include "aurora/rmlui.hpp"
#include "RmlUi/Core/RenderInterface.h"

namespace aurora::webgpu {
struct TextureWithSampler;
} // namespace aurora::webgpu

namespace aurora::rmlui {

struct PipelineConfig;

inline constexpr bool EnableMsaa = false;
inline constexpr uint32_t LayerSampleCount = EnableMsaa ? 4 : 1;
inline constexpr uint32_t MaxBlurRadius = 3;
inline constexpr size_t MaxGradientStops = 16;
inline constexpr size_t GradientStopPositionGroupCount = (MaxGradientStops + 3) / 4;

struct UniformBlock {
  Rml::Matrix4f MVP;
  Rml::Vector4f translation;
  float Gamma;
};

struct BlurUniformBlock {
  Rml::Vector2f texelOffset;
  float radius;
  float padding;
  Rml::Vector2f texCoordMin;
  Rml::Vector2f texCoordMax;
  Rml::Vector4f weights;
};

struct DropShadowUniformBlock {
  Rml::Vector4f color;
  Rml::Vector2f uvOffset;
  Rml::Vector2f texCoordMin;
  Rml::Vector2f texCoordMax;
};

struct SimpleFilterUniformBlock {
  Rml::ColumnMajorMatrix4f matrix;
  Rml::Vector4f opacity;
};

struct GradientUniformBlock {
  int32_t function;
  int32_t numStops;
  Rml::Vector2f p;
  Rml::Vector2f v;
  Rml::Vector2f padding;
  std::array<Rml::Vector4f, MaxGradientStops> stopColors;
  std::array<Rml::Vector4f, GradientStopPositionGroupCount> stopPositions;
};

struct TexCoordLimits {
  Rml::Vector2f min;
  Rml::Vector2f max;
};

enum class BaseLayerContent {
  Transparent,
  Scene,
};

class WebGPURenderInterface : public Rml::RenderInterface {
public:
  static constexpr wgpu::TextureFormat ClipMaskStencilFormat = wgpu::TextureFormat::Stencil8;

  enum class PipelineType {
    Normal,
    Masked,
    ClipReplace,
    ClipIntersect,
    Count,
  };

  enum class BlitPipelineType {
    Blend,
    BlendMasked,
    Replace,
    ReplaceMasked,
    Count,
  };

private:
  struct RenderTarget {
    wgpu::Texture texture;
    wgpu::TextureView view;
    wgpu::Texture multisampleTexture;
    wgpu::TextureView multisampleView;
    wgpu::Extent3D size;
  };

  struct UniformCacheEntry {
    UniformBlock value{};
    gfx::Range range{};
    bool valid = false;
  };

  struct PipelineCacheEntry {
    std::array<uint32_t, 9> key{};
    gfx::PipelineRef ref = 0;
    bool valid = false;
  };

  struct TextureBindGroupCacheEntry {
    uintptr_t identity = 0;
    wgpu::TextureView view;
    gfx::BindGroupRef ref = 0;
    bool valid = false;
  };

  struct TextDraw {
    Rml::CompiledGeometryHandle geometry;
    Rml::Vector2f translation;
  };

  static constexpr uint32_t UniformCacheCapacity = 8;
  static constexpr size_t PipelineCacheCapacity = 24;
  static constexpr size_t TextureBindGroupCacheCapacity = 32;

  wgpu::TextureView m_frameSeedView;

  wgpu::TextureFormat m_renderTargetFormat = wgpu::TextureFormat::Undefined;
  wgpu::Texture m_clipMaskStencilTexture;
  wgpu::TextureView m_clipMaskStencilView;
  wgpu::Extent3D m_clipMaskStencilSize{};
  wgpu::Extent3D m_frameSize{};
  gfx::Viewport m_viewport{};

  Rml::TextureHandle m_nullTexture = 0;
  Rml::CompiledGeometryHandle m_clipResetGeometry = 0;
  Rml::Vector2i m_clipResetGeometrySize{};
  std::array<Rml::Vertex, 4> m_clipResetVertices{};
  std::vector<RenderTarget> m_layers;
  std::array<RenderTarget, 3> m_postprocessTargets{};
  RenderTarget m_blendMaskTarget{};
  uint32_t m_postprocessUsed = 0; // m_uiFrame the targets were last needed in
  static constexpr uint32_t PostprocessIdleFrames = 300;
  void EnsurePostprocessTargets();
  std::vector<Rml::LayerHandle> m_layerStack;
  Rml::LayerHandle m_activeLayer = 0;
  Rml::LayerHandle m_nextLayer = 1;
  BaseLayerContent m_baseLayerContent = BaseLayerContent::Transparent;

  Rml::Vector2i m_windowSize{};
  Rml::Matrix4f m_translationMatrix = Rml::Matrix4f::Identity();
  bool m_identityTransform = true;
  Rml::Rectanglei m_scissorRegion{};

  float m_gamma = 0.0f;
  bool m_enableScissorRegion = false;
  bool m_clipMaskEnabled = false;
  bool m_frameActive = false;
  bool m_passActive = false;
  bool m_frameRenderingStarted = false;
  // [MP6] What this frame drew, in target pixels (DrawnBounds): the union of
  // its geometry, or everything when something cannot be bounded (a
  // transform, a filter, the scene as backdrop).
  float m_drawnMin[2] = {0.f, 0.f};
  float m_drawnMax[2] = {0.f, 0.f};
  bool m_drawnAny = false;
  bool m_drawnEverywhere = false;
  void NoteDrawn(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation) noexcept;

  // [MP6] The deferred frame (BeginDeferredFrame): its operations so far,
  // their signature, and what BeginFrame is to be called with.
  struct DeferredOp {
    enum class Type : uint8_t { Geometry, Shader, ClipMask, EnableClipMask, EnableScissor, Scissor, Transform };
    Type type;
    bool flag = false;
    Rml::ClipMaskOperation clipOperation{};
    Rml::CompiledGeometryHandle geometry = 0;
    Rml::CompiledShaderHandle shader = 0;
    Rml::TextureHandle texture = 0;
    Rml::Vector2f translation{};
    Rml::Rectanglei region{};
    Rml::Matrix4f matrix{};
  };
  bool m_deferring = false;
  bool m_deferredVolatile = false; // something in it changes without the calls changing
  uint64_t m_deferredSignature = 0;
  std::vector<DeferredOp> m_deferred;
  webgpu::TextureWithSampler m_deferredTarget, m_deferredSceneTarget;
  BaseLayerContent m_deferredBase = BaseLayerContent::Transparent;
  void Sign(uint64_t value) noexcept;
  void SignBytes(const void* data, size_t size) noexcept;
  // Starts the frame for real and draws what was listed; drawing goes on directly.
  void PromoteDeferredFrame();
  uint32_t m_stencilRef = 0;
  uint64_t m_deviceGeneration = 0;
  uintptr_t m_deviceIdentity = 0;
  std::array<UniformCacheEntry, UniformCacheCapacity> m_uniformCache{};
  uint32_t m_uniformCacheNext = 0;
  gfx::Range m_geometryTransformPaletteRange{};
  bool m_geometryTransformPaletteValid = false;
  std::array<PipelineCacheEntry, PipelineCacheCapacity> m_pipelineCache{};
  std::array<TextureBindGroupCacheEntry, TextureBindGroupCacheCapacity> m_textureBindGroupCache{};
  size_t m_pipelineCacheNext = 0;
  size_t m_textureBindGroupCacheNext = 0;
  gfx::BindGroupRef m_uniformBindGroupRef = 0;
  gfx::BindGroupRef m_transformPaletteBindGroupRef = 0;
  std::vector<TextDraw> m_textDraws;
  std::vector<Rml::Vertex> m_textBatchVertices;
  std::vector<uint32_t> m_textBatchIndices;
  size_t m_textVertexCount = 0;
  size_t m_textIndexCount = 0;
  Rml::TextureHandle m_textTexture = 0;
  gfx::PipelineRef m_textPipeline = 0;

  void FlushTextBatch();

  gfx::Range SetupRenderState(const Rml::Vector2f& translation, bool opaqueScene = false, float maskMode = 0.f);
  void ResetUniformCache() noexcept;
  void ResetFrameStateCache() noexcept;
  gfx::PipelineRef FramePipeline(const PipelineConfig& config);
  gfx::BindGroupRef FrameTextureBindGroup(const wgpu::TextureView& view);
  gfx::BindGroupRef FrameUniformBindGroup();
  gfx::BindGroupRef FrameTransformPaletteBindGroup();

  void EnsureRenderTarget(RenderTarget& target, const char* label, const wgpu::Extent3D& size,
                          bool multisampled = false);
  void EnsureFrameTargets(const wgpu::Extent3D& size);
  Rml::Rectanglei GetActiveScissorRegion() const;
  TexCoordLimits GetPostprocessTexCoordLimits() const;
  TexCoordLimits GetPostprocessTexCoordLimits(Rml::Rectanglei region) const;
  void BeginRenderTargetPass(const wgpu::TextureView& view, wgpu::LoadOp loadOp, const char* label,
                             bool clearStencil = false);
  void BeginLayerPass(Rml::LayerHandle layer, wgpu::LoadOp loadOp, const char* label, bool clearStencil = false,
                      bool resolveMultisampled = true);
  void EnsureFrameRenderingStarted();
  void EnsureActiveLayerPass(const char* label);
  void EndActivePass();
  void ApplyViewport() const;
  void ApplyFullFrameScissor() const;
  void ApplyScissorRegion(Rml::Rectanglei region) const;
  void CreateNullTexture();
  void EnsureClipResetGeometry();
  void ApplyScissorRegion();
  void DrawGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture,
                    gfx::PipelineRef pipeline, float maskMode = 0.f, bool transformPalette = false,
                    bool setBlendConstant = false);
  void DrawFullscreenTexture(gfx::BindGroupRef bindGroup, gfx::PipelineRef pipeline,
                             gfx::BindGroupRef extraBindGroup = 0, gfx::Range extraUniformRange = {},
                             bool extraBindGroupHasDynamicOffset = true, std::array<float, 4> blendConstant = {},
                             bool hasBlendConstant = false);
  void CompositeToTarget(gfx::BindGroupRef bindGroup, const wgpu::TextureView& view, wgpu::LoadOp loadOp,
                         gfx::PipelineRef pipeline, const char* label, gfx::BindGroupRef extraBindGroup = 0,
                         gfx::Range extraUniformRange = {}, bool extraBindGroupHasDynamicOffset = true,
                         std::array<float, 4> blendConstant = {}, bool hasBlendConstant = false);
  void RenderBlur(float sigma, const RenderTarget& sourceDestination, const RenderTarget& temp);
  size_t RenderFilters(Rml::Span<const Rml::CompiledFilterHandle> filters);

public:
  Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices,
                                              Rml::Span<const int> indices) override;
  void RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation,
                      Rml::TextureHandle texture) override;
  void ReleaseGeometry(Rml::CompiledGeometryHandle geometry) override;
  Rml::TextureHandle LoadTexture(Rml::Vector2i& dimensions, const Rml::String& source) override;
  Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i source_dimensions) override;
  void ReleaseTexture(Rml::TextureHandle texture) override;
  void EnableScissorRegion(bool enable) override;
  void SetScissorRegion(Rml::Rectanglei region) override;
  void EnableClipMask(bool enable) override;
  void RenderToClipMask(Rml::ClipMaskOperation operation, Rml::CompiledGeometryHandle geometry,
                        Rml::Vector2f translation) override;
  void SetTransform(const Rml::Matrix4f* transform) override;
  Rml::LayerHandle PushLayer() override;
  void CompositeLayers(Rml::LayerHandle source, Rml::LayerHandle destination, Rml::BlendMode blend_mode,
                       Rml::Span<const Rml::CompiledFilterHandle> filters) override;
  void PopLayer() override;
  Rml::TextureHandle SaveLayerAsTexture() override;
  Rml::CompiledFilterHandle SaveLayerAsMaskImage() override;
  Rml::CompiledFilterHandle CompileFilter(const Rml::String& name, const Rml::Dictionary& parameters) override;
  void ReleaseFilter(Rml::CompiledFilterHandle filter) override;
  Rml::CompiledShaderHandle CompileShader(const Rml::String& name, const Rml::Dictionary& parameters) override;
  void RenderShader(Rml::CompiledShaderHandle shader, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation,
                    Rml::TextureHandle texture) override;
  void ReleaseShader(Rml::CompiledShaderHandle shader) override;

  void BeginFrame(const webgpu::TextureWithSampler& target, const webgpu::TextureWithSampler& scene_target,
                  BaseLayerContent baseLayerContent);
  bool EndFrame();
  // [MP6] A frame that is rendered only if it differs from the last one.
  // Between these two calls the simple operations are listed, not drawn.
  // FinishDeferredFrame(reusable, signature): `signature` is the last
  // rendered frame's on entry (when `reusable`) and this frame's on return.
  enum class FrameOutcome { Empty, Rendered, Unchanged };
  void BeginDeferredFrame(const webgpu::TextureWithSampler& target, const webgpu::TextureWithSampler& scene_target,
                          BaseLayerContent baseLayerContent);
  FrameOutcome FinishDeferredFrame(bool reusable, uint64_t& signature);
  // [MP6] The rectangle the last frame drew in (x, y, width, height in target
  // pixels, clamped to the target); false when it may have drawn anywhere.
  bool DrawnBounds(uint32_t out[4]) const noexcept;
  void SetWindowSize(const Rml::Vector2i& window_size) { m_windowSize = window_size; }
  void SetRenderTargetFormat(wgpu::TextureFormat render_target_format) {
    if (m_renderTargetFormat != render_target_format) {
      m_renderTargetFormat = render_target_format;
      ResetFrameStateCache();
    }
  }
  wgpu::TextureView GetClipMaskStencilView(const wgpu::Extent3D& size);

  void CreateDeviceObjects();

  void SetGeometryTransformPalette(std::span<const GeometryTransform> transforms) noexcept;

  // Sources of image textures no frame has drawn for more than idleFrames
  // UI frames, for Rml::ReleaseTexture (RmlUi reloads one if it is drawn again).
  std::vector<Rml::String> IdleImageSources(uint32_t idleFrames) const;

private:
  Rml::TextureHandle TrackImageTexture(Rml::TextureHandle handle, const Rml::String& source);
  uint32_t m_uiFrame = 0;
  std::unordered_set<void*> m_imageTextures; // ShaderTextureData* of LoadTexture images

public:

  void NewFrame();
};
} // namespace aurora::rmlui
