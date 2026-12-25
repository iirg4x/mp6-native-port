// mp6_upscale.dll -- runs NVIDIA DLSS, Intel XeSS and AMD FSR for the Windows
// build. The C ABI and the cross-device protocol are described in
// third_party/aurora/lib/gfx/upscale_helper_api.h.
//
// Built with MSVC (tools/build_upscale_helper.py) because NVIDIA's NGX is an
// MSVC static library. XeSS and FSR are loaded from their own DLLs at runtime,
// so a missing vendor DLL only removes that backend.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#ifdef MP6UP_WITH_DAWN
#include <delayimp.h>
#include <dawn/native/D3D12Backend.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>

#include "../../third_party/aurora/lib/gfx/upscale_helper_api.h"

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include <xess/xess.h>
#include <xess/xess_d3d12.h>

#include <ffx_api.h>
#include <ffx_upscale.h>
#include <dx12/ffx_api_dx12.h>

using Microsoft::WRL::ComPtr;

#ifdef MP6UP_WITH_DAWN
static FARPROC WINAPI use_loaded_dawn(unsigned event, PDelayLoadInfo info) {
  if (event != dliNotePreLoadLibrary || std::strcmp(info->szDll, "webgpu_dawn.dll") != 0) {
    return nullptr;
  }
  // The game owns the loaded runtime for the helper's whole lifetime.
  return reinterpret_cast<FARPROC>(GetModuleHandleW(L"webgpu_dawn.dll"));
}

extern "C" const PfnDliHook __pfnDliNotifyHook2 = use_loaded_dawn;
#endif

namespace {
mp6up_log_fn g_log = nullptr;

void logf(int level, const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (g_log) g_log(level, buf);
}

ComPtr<ID3D12Device> g_device;
ComPtr<ID3D12CommandQueue> g_queue;
// The device and queue are Dawn's own: the helper's lists run in submission
// order with Dawn's, so neither side waits on the other's fence.
bool g_sharedQueue = false;
ComPtr<ID3D12Fence> g_fence;
HANDLE g_fenceHandle = nullptr;
uint64_t g_fenceValue = 0;
HANDLE g_fenceEvent = nullptr;

constexpr int kAllocators = 3;
ComPtr<ID3D12CommandAllocator> g_allocators[kAllocators];
uint64_t g_allocatorValue[kAllocators] = {};
int g_allocatorIndex = 0;
ComPtr<ID3D12GraphicsCommandList> g_list;

std::unordered_map<HANDLE, ComPtr<ID3D12Fence>> g_waitFences;

struct Target {
  ComPtr<ID3D12Resource> resource;
  HANDLE handle = nullptr;
  void release() {
    if (handle) CloseHandle(handle);
    handle = nullptr;
    resource.Reset();
  }
};
Target g_color, g_depth, g_motion, g_output;
mp6up_targets g_config{};
bool g_configured = false;

uint32_t g_supported = 0;
std::string g_names[4];

// "310.9.16" from a DLL's version resource, looked up beside the game.
std::string file_version(const wchar_t* dll) {
  HMODULE self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&file_version), &self);
  wchar_t path[MAX_PATH];
  const DWORD len = GetModuleFileNameW(self, path, MAX_PATH);
  std::wstring full(path, len);
  full = full.substr(0, full.find_last_of(L"\\/") + 1) + dll;
  DWORD ignored = 0;
  const DWORD size = GetFileVersionInfoSizeW(full.c_str(), &ignored);
  if (!size) return {};
  std::string data(size, '\0');
  VS_FIXEDFILEINFO* info = nullptr;
  UINT infoLen = 0;
  if (!GetFileVersionInfoW(full.c_str(), 0, size, data.data()) ||
      !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &infoLen) || !info) {
    return {};
  }
  char buf[48];
  snprintf(buf, sizeof(buf), "%u.%u.%u", unsigned(HIWORD(info->dwFileVersionMS)), unsigned(LOWORD(info->dwFileVersionMS)),
           unsigned(HIWORD(info->dwFileVersionLS)));
  return buf;
}

void wait_idle() {
  if (!g_fence || g_fence->GetCompletedValue() >= g_fenceValue) return;
  g_fence->SetEventOnCompletion(g_fenceValue, g_fenceEvent);
  WaitForSingleObject(g_fenceEvent, 5000);
}

bool make_target(Target& t, uint32_t w, uint32_t h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, const wchar_t* name) {
  t.release();
  const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC desc{
      .Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      .Width = w,
      .Height = h,
      .DepthOrArraySize = 1,
      .MipLevels = 1,
      .Format = format,
      .SampleDesc = {1, 0},
      .Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN,
      .Flags = flags | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS,
  };
  if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON,
                                               nullptr, IID_PPV_ARGS(&t.resource)))) {
    logf(2, "CreateCommittedResource failed for %ls (%ux%u, format %d)", name, w, h, int(format));
    return false;
  }
  t.resource->SetName(name);
  if (FAILED(g_device->CreateSharedHandle(t.resource.Get(), nullptr, GENERIC_ALL, nullptr, &t.handle))) {
    logf(2, "CreateSharedHandle failed for %ls", name);
    t.release();
    return false;
  }
  return true;
}

ID3D12GraphicsCommandList* begin_list() {
  g_allocatorIndex = (g_allocatorIndex + 1) % kAllocators;
  auto& alloc = g_allocators[g_allocatorIndex];
  const uint64_t last = g_allocatorValue[g_allocatorIndex];
  if (last && g_fence->GetCompletedValue() < last) {
    g_fence->SetEventOnCompletion(last, g_fenceEvent);
    WaitForSingleObject(g_fenceEvent, 5000);
  }
  alloc->Reset();
  g_list->Reset(alloc.Get(), nullptr);
  return g_list.Get();
}

uint64_t submit_list() {
  g_list->Close();
  ID3D12CommandList* lists[] = {g_list.Get()};
  g_queue->ExecuteCommandLists(1, lists);
  g_queue->Signal(g_fence.Get(), ++g_fenceValue);
  g_allocatorValue[g_allocatorIndex] = g_fenceValue;
  return g_fenceValue;
}

void transition(ID3D12GraphicsCommandList* list, std::initializer_list<std::pair<ID3D12Resource*, D3D12_RESOURCE_STATES>> to,
                bool toCommon) {
  D3D12_RESOURCE_BARRIER barriers[8];
  UINT n = 0;
  for (const auto& [res, state] : to) {
    if (!res || state == D3D12_RESOURCE_STATE_COMMON) continue;
    D3D12_RESOURCE_BARRIER& b = barriers[n++];
    b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = toCommon ? state : D3D12_RESOURCE_STATE_COMMON;
    b.Transition.StateAfter = toCommon ? D3D12_RESOURCE_STATE_COMMON : state;
  }
  if (n) list->ResourceBarrier(n, barriers);
}

// ---------------------------------------------------------------- DLSS ----
namespace dlss {
bool g_init = false;
NVSDK_NGX_Parameter* g_params = nullptr;
NVSDK_NGX_Handle* g_feature = nullptr;

NVSDK_NGX_PerfQuality_Value perf(int quality) {
  switch (quality) {
  case MP6UP_QUALITY_NATIVE: return NVSDK_NGX_PerfQuality_Value_DLAA;
  case MP6UP_QUALITY_ULTRA_QUALITY: return NVSDK_NGX_PerfQuality_Value_UltraQuality;
  case MP6UP_QUALITY_QUALITY: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
  case MP6UP_QUALITY_BALANCED: return NVSDK_NGX_PerfQuality_Value_Balanced;
  case MP6UP_QUALITY_PERFORMANCE: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
  default: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
  }
}

void probe(const wchar_t* dataPath) {
  // Any GUID-shaped string identifies the project to the driver.
  const NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID(
      "8f3d2a61-5c47-4b1e-9e0a-6d2c7b5f4e19", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
      dataPath ? dataPath : L".", g_device.Get());
  if (NVSDK_NGX_FAILED(r)) {
    logf(0, "DLSS unavailable: NGX init 0x%08x", unsigned(r));
    return;
  }
  g_init = true;
  if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_GetCapabilityParameters(&g_params)) || !g_params) {
    logf(0, "DLSS unavailable: no capability parameters");
    return;
  }
  int available = 0;
  g_params->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
  if (!available) {
    int needsDriver = 0;
    unsigned major = 0, minor = 0;
    g_params->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
    g_params->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMajor, &major);
    g_params->Get(NVSDK_NGX_Parameter_SuperSampling_MinDriverVersionMinor, &minor);
    logf(0, "DLSS unavailable on this GPU%s", needsDriver ? " (driver update needed)" : "");
    return;
  }
  char name[64];
  const std::string version = file_version(L"nvngx_dlss.dll");
  snprintf(name, sizeof(name), version.empty() ? "DLSS" : "DLSS %s", version.c_str());
  g_names[MP6UP_BACKEND_DLSS] = name;
  g_supported |= 1u << MP6UP_BACKEND_DLSS;
  logf(0, "%s available", name);
}

bool render_size(int quality, uint32_t ow, uint32_t oh, uint32_t* rw, uint32_t* rh) {
  unsigned w = 0, h = 0, maxW, maxH, minW, minH;
  float sharp = 0.f;
  if (NVSDK_NGX_FAILED(NGX_DLSS_GET_OPTIMAL_SETTINGS(g_params, ow, oh, perf(quality), &w, &h, &maxW, &maxH, &minW,
                                                     &minH, &sharp)) ||
      !w || !h) {
    return false;
  }
  *rw = w;
  *rh = h;
  return true;
}

void release() {
  if (g_feature) NVSDK_NGX_D3D12_ReleaseFeature(g_feature);
  g_feature = nullptr;
}

bool configure(const mp6up_targets& t) {
  release();
  NVSDK_NGX_DLSS_Create_Params create{};
  create.Feature.InWidth = t.renderWidth;
  create.Feature.InHeight = t.renderHeight;
  create.Feature.InTargetWidth = t.outputWidth;
  create.Feature.InTargetHeight = t.outputHeight;
  create.Feature.InPerfQualityValue = perf(t.quality);
  create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                (t.depthInverted ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0);
  auto* list = begin_list();
  const NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSS_EXT(list, 1, 1, &g_feature, g_params, &create);
  submit_list();
  wait_idle();
  if (NVSDK_NGX_FAILED(r)) {
    logf(2, "DLSS feature creation failed: 0x%08x", unsigned(r));
    g_feature = nullptr;
    return false;
  }
  return true;
}

bool evaluate(ID3D12GraphicsCommandList* list, const mp6up_eval& e) {
  NVSDK_NGX_D3D12_DLSS_Eval_Params p{};
  p.Feature.pInColor = g_color.resource.Get();
  p.Feature.pInOutput = g_output.resource.Get();
  p.pInDepth = g_depth.resource.Get();
  p.pInMotionVectors = g_motion.resource.Get();
  p.InJitterOffsetX = e.jitterX;
  p.InJitterOffsetY = e.jitterY;
  p.InRenderSubrectDimensions = {g_config.renderWidth, g_config.renderHeight};
  p.InReset = e.reset;
  p.InMVScaleX = float(g_config.renderWidth);
  p.InMVScaleY = float(g_config.renderHeight);
  p.InFrameTimeDeltaInMsec = e.frameTimeMs;
  const NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSS_EXT(list, g_feature, g_params, &p);
  if (NVSDK_NGX_FAILED(r)) {
    logf(2, "DLSS evaluate failed: 0x%08x", unsigned(r));
    return false;
  }
  return true;
}

void shutdown() {
  release();
  if (g_params) NVSDK_NGX_D3D12_DestroyParameters(g_params);
  g_params = nullptr;
  if (g_init) NVSDK_NGX_D3D12_Shutdown1(g_device.Get());
  g_init = false;
}
} // namespace dlss

// ---------------------------------------------------------------- XeSS ----
namespace xess {
HMODULE g_dll = nullptr;
decltype(&xessD3D12CreateContext) CreateContext;
decltype(&xessD3D12Init) Init;
decltype(&xessD3D12Execute) Execute;
decltype(&xessDestroyContext) DestroyContext;
decltype(&xessGetOptimalInputResolution) GetOptimalInputResolution;
decltype(&xessSetVelocityScale) SetVelocityScale;
decltype(&xessGetVersion) GetVersion;
xess_context_handle_t g_ctx = nullptr;

xess_quality_settings_t setting(int quality) {
  switch (quality) {
  case MP6UP_QUALITY_NATIVE: return XESS_QUALITY_SETTING_AA;
  case MP6UP_QUALITY_ULTRA_QUALITY: return XESS_QUALITY_SETTING_ULTRA_QUALITY;
  case MP6UP_QUALITY_QUALITY: return XESS_QUALITY_SETTING_QUALITY;
  case MP6UP_QUALITY_BALANCED: return XESS_QUALITY_SETTING_BALANCED;
  case MP6UP_QUALITY_PERFORMANCE: return XESS_QUALITY_SETTING_PERFORMANCE;
  default: return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
  }
}

template <typename T>
bool load(T& fn, const char* name) {
  fn = reinterpret_cast<T>(GetProcAddress(g_dll, name));
  return fn != nullptr;
}

void probe() {
  g_dll = LoadLibraryW(L"libxess.dll");
  if (!g_dll) {
    logf(0, "XeSS unavailable: libxess.dll not found");
    return;
  }
  if (!load(CreateContext, "xessD3D12CreateContext") || !load(Init, "xessD3D12Init") ||
      !load(Execute, "xessD3D12Execute") || !load(DestroyContext, "xessDestroyContext") ||
      !load(GetOptimalInputResolution, "xessGetOptimalInputResolution") ||
      !load(SetVelocityScale, "xessSetVelocityScale") || !load(GetVersion, "xessGetVersion")) {
    logf(1, "XeSS unavailable: libxess.dll lacks an entry point");
    return;
  }
  if (CreateContext(g_device.Get(), &g_ctx) != XESS_RESULT_SUCCESS || !g_ctx) {
    logf(0, "XeSS unavailable on this GPU");
    g_ctx = nullptr;
    return;
  }
  xess_version_t v{};
  GetVersion(&v);
  char name[64];
  snprintf(name, sizeof(name), "XeSS %u.%u.%u", unsigned(v.major), unsigned(v.minor), unsigned(v.patch));
  g_names[MP6UP_BACKEND_XESS] = name;
  g_supported |= 1u << MP6UP_BACKEND_XESS;
  logf(0, "%s available", name);
}

bool render_size(int quality, uint32_t ow, uint32_t oh, uint32_t* rw, uint32_t* rh) {
  const xess_2d_t out{ow, oh};
  xess_2d_t opt{}, mn{}, mx{};
  if (GetOptimalInputResolution(g_ctx, &out, setting(quality), &opt, &mn, &mx) != XESS_RESULT_SUCCESS || !opt.x) {
    return false;
  }
  *rw = opt.x;
  *rh = opt.y;
  return true;
}

bool configure(const mp6up_targets& t) {
  xess_d3d12_init_params_t init{};
  init.outputResolution = {t.outputWidth, t.outputHeight};
  init.qualitySetting = setting(t.quality);
  init.initFlags = XESS_INIT_FLAG_LDR_INPUT_COLOR | (t.depthInverted ? XESS_INIT_FLAG_INVERTED_DEPTH : 0);
  const xess_result_t r = Init(g_ctx, &init);
  if (r != XESS_RESULT_SUCCESS) {
    logf(2, "XeSS init failed: %d", int(r));
    return false;
  }
  // The motion texture holds UV deltas; XeSS wants render pixels.
  SetVelocityScale(g_ctx, float(t.renderWidth), float(t.renderHeight));
  return true;
}

bool evaluate(ID3D12GraphicsCommandList* list, const mp6up_eval& e) {
  xess_d3d12_execute_params_t p{};
  p.pColorTexture = g_color.resource.Get();
  p.pVelocityTexture = g_motion.resource.Get();
  p.pDepthTexture = g_depth.resource.Get();
  p.pOutputTexture = g_output.resource.Get();
  p.jitterOffsetX = e.jitterX;
  p.jitterOffsetY = e.jitterY;
  p.exposureScale = 1.f;
  p.resetHistory = e.reset ? 1 : 0;
  p.inputWidth = g_config.renderWidth;
  p.inputHeight = g_config.renderHeight;
  const xess_result_t r = Execute(g_ctx, list, &p);
  if (r != XESS_RESULT_SUCCESS) {
    logf(2, "XeSS execute failed: %d", int(r));
    return false;
  }
  return true;
}

void shutdown() {
  if (g_ctx) DestroyContext(g_ctx);
  g_ctx = nullptr;
}
} // namespace xess

// ----------------------------------------------------------------- FSR ----
namespace fsr {
HMODULE g_dll = nullptr;
PfnFfxCreateContext CreateContext;
PfnFfxDestroyContext DestroyContext;
PfnFfxDispatch Dispatch;
PfnFfxQuery Query;
ffxContext g_ctx = nullptr;
LARGE_INTEGER g_last{};

uint32_t mode(int quality) {
  switch (quality) {
  case MP6UP_QUALITY_NATIVE: return FFX_UPSCALE_QUALITY_MODE_NATIVEAA;
  case MP6UP_QUALITY_ULTRA_QUALITY:
  case MP6UP_QUALITY_QUALITY: return FFX_UPSCALE_QUALITY_MODE_QUALITY;
  case MP6UP_QUALITY_BALANCED: return FFX_UPSCALE_QUALITY_MODE_BALANCED;
  case MP6UP_QUALITY_PERFORMANCE: return FFX_UPSCALE_QUALITY_MODE_PERFORMANCE;
  default: return FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE;
  }
}

void message(uint32_t type, const wchar_t* text) {
  char buf[400];
  WideCharToMultiByte(CP_UTF8, 0, text, -1, buf, sizeof(buf), nullptr, nullptr);
  logf(type == FFX_API_MESSAGE_TYPE_ERROR ? 2 : 1, "FSR: %s", buf);
}

void release() {
  if (g_ctx) DestroyContext(&g_ctx, nullptr);
  g_ctx = nullptr;
}

bool create(uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, bool depthInverted) {
  release();
  ffxCreateBackendDX12Desc backend{};
  backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
  backend.device = g_device.Get();
  ffxCreateContextDescUpscale desc{};
  desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
  desc.header.pNext = &backend.header;
  desc.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | (depthInverted ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0);
  desc.maxRenderSize = {rw, rh};
  desc.maxUpscaleSize = {ow, oh};
  desc.fpMessage = message;
  const ffxReturnCode_t r = CreateContext(&g_ctx, &desc.header, nullptr);
  if (r != FFX_API_RETURN_OK) {
    g_ctx = nullptr;
    logf(2, "FSR context creation failed: %u", unsigned(r));
    return false;
  }
  return true;
}

void probe() {
  g_dll = LoadLibraryW(L"amd_fidelityfx_loader_dx12.dll");
  if (!g_dll) {
    logf(0, "FSR unavailable: amd_fidelityfx_loader_dx12.dll not found");
    return;
  }
  CreateContext = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(g_dll, "ffxCreateContext"));
  DestroyContext = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(g_dll, "ffxDestroyContext"));
  Dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(g_dll, "ffxDispatch"));
  Query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(g_dll, "ffxQuery"));
  if (!CreateContext || !DestroyContext || !Dispatch || !Query) {
    logf(1, "FSR unavailable: loader lacks an entry point");
    return;
  }
  // A small trial context tells whether the provider runs on this GPU and
  // which version (FSR 4 on RDNA 4, FSR 3.1 elsewhere) it picked.
  if (!create(64, 64, 128, 128, true)) {
    logf(0, "FSR unavailable on this GPU");
    return;
  }
  ffxQueryGetProviderVersion q{};
  q.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
  char name[64];
  if (Query(&g_ctx, &q.header) == FFX_API_RETURN_OK && q.versionName) {
    snprintf(name, sizeof(name), "FSR %s", q.versionName);
  } else {
    snprintf(name, sizeof(name), "FSR");
  }
  release();
  g_names[MP6UP_BACKEND_FSR] = name;
  g_supported |= 1u << MP6UP_BACKEND_FSR;
  logf(0, "%s available", name);
}

bool render_size(int quality, uint32_t ow, uint32_t oh, uint32_t* rw, uint32_t* rh) {
  ffxQueryDescUpscaleGetRenderResolutionFromQualityMode q{};
  q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
  q.displayWidth = ow;
  q.displayHeight = oh;
  q.qualityMode = mode(quality);
  q.pOutRenderWidth = rw;
  q.pOutRenderHeight = rh;
  if (Query(nullptr, &q.header) == FFX_API_RETURN_OK && *rw && *rh) return true;
  // Older loaders want a context for this query: use FSR's fixed ratios.
  static constexpr float kRatio[] = {1.f, 1.5f, 1.5f, 1.7f, 2.f, 3.f};
  const float ratio = kRatio[std::clamp(quality, 0, 5)];
  *rw = std::max(1u, uint32_t(std::lround(ow / ratio)));
  *rh = std::max(1u, uint32_t(std::lround(oh / ratio)));
  return true;
}

bool configure(const mp6up_targets& t) {
  QueryPerformanceCounter(&g_last);
  return create(t.renderWidth, t.renderHeight, t.outputWidth, t.outputHeight, t.depthInverted != 0);
}

bool evaluate(ID3D12GraphicsCommandList* list, const mp6up_eval& e) {
  ffxDispatchDescUpscale d{};
  d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
  d.commandList = list;
  d.color = ffxApiGetResourceDX12(g_color.resource.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
  d.depth = ffxApiGetResourceDX12(g_depth.resource.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
  d.motionVectors = ffxApiGetResourceDX12(g_motion.resource.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
  d.output = ffxApiGetResourceDX12(g_output.resource.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
  d.jitterOffset = {e.jitterX, e.jitterY};
  d.motionVectorScale = {float(g_config.renderWidth), float(g_config.renderHeight)};
  d.renderSize = {g_config.renderWidth, g_config.renderHeight};
  d.upscaleSize = {g_config.outputWidth, g_config.outputHeight};
  d.enableSharpening = false;
  d.frameTimeDelta = e.frameTimeMs > 0.f ? e.frameTimeMs : 16.6f;
  d.preExposure = 1.f;
  d.reset = e.reset != 0;
  // GX cameras carry no metric scale; these only tune FSR's heuristics.
  d.cameraNear = 1.f;
  d.cameraFar = 10000.f;
  d.cameraFovAngleVertical = 0.8f;
  d.viewSpaceToMetersFactor = 0.01f;
  d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
  const ffxReturnCode_t r = Dispatch(&g_ctx, &d.header);
  if (r != FFX_API_RETURN_OK) {
    logf(2, "FSR dispatch failed: %u", unsigned(r));
    return false;
  }
  return true;
}

void shutdown() { release(); }
} // namespace fsr

ID3D12Fence* wait_fence(HANDLE handle) {
  if (!handle) return nullptr;
  auto it = g_waitFences.find(handle);
  if (it != g_waitFences.end()) return it->second.Get();
  ComPtr<ID3D12Fence> fence;
  if (FAILED(g_device->OpenSharedHandle(handle, IID_PPV_ARGS(&fence)))) {
    logf(2, "OpenSharedHandle failed for a wait fence");
    return nullptr;
  }
  return g_waitFences.emplace(handle, std::move(fence)).first->second.Get();
}

void release_targets() {
  g_color.release();
  g_depth.release();
  g_motion.release();
  g_output.release();
}

// With no device given, opens the helper's own device and queue on the adapter.
int init_device(const mp6up_init_desc* desc, ComPtr<ID3D12Device> device, ComPtr<ID3D12CommandQueue> queue) {
  if (!desc || desc->abi != MP6UP_ABI) return 1;
  g_log = desc->log;
  ComPtr<IDXGIFactory4> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return 2;
  const LUID luid{desc->luidLowPart, desc->luidHighPart};
  ComPtr<IDXGIAdapter1> adapter;
  if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) {
    logf(2, "adapter LUID not found");
    return 3;
  }
  g_sharedQueue = device && queue;
  if (g_sharedQueue) {
    g_device = std::move(device);
    g_queue = std::move(queue);
  } else {
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_device)))) {
      logf(2, "D3D12CreateDevice failed");
      return 4;
    }
    const D3D12_COMMAND_QUEUE_DESC qd{.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (FAILED(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue)))) return 5;
    g_queue->SetName(L"MP6 upscaler queue");
  }
  if (FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g_fence)))) return 6;
  if (FAILED(g_device->CreateSharedHandle(g_fence.Get(), nullptr, GENERIC_ALL, nullptr, &g_fenceHandle))) return 7;
  g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  for (auto& a : g_allocators) {
    if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return 8;
  }
  if (FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_allocators[0].Get(), nullptr,
                                         IID_PPV_ARGS(&g_list)))) {
    return 9;
  }
  g_list->Close();

  DXGI_ADAPTER_DESC1 ad{};
  adapter->GetDesc1(&ad);
  logf(0, g_sharedQueue ? "upscalers use Dawn's D3D12 graphics queue on %ls" : "upscaler device on %ls",
       ad.Description);
  dlss::probe(desc->dataPath);
  xess::probe();
  fsr::probe();
  return 0;
}

#ifdef MP6UP_WITH_DAWN
bool bind_dawn_exports() {
  if (!GetModuleHandleW(L"webgpu_dawn.dll")) {
    return false;
  }
  __try {
    return SUCCEEDED(__HrLoadAllImportsForDll("webgpu_dawn.dll"));
  } __except (GetExceptionCode() == VcppException(ERROR_SEVERITY_ERROR, ERROR_MOD_NOT_FOUND) ||
              GetExceptionCode() == VcppException(ERROR_SEVERITY_ERROR, ERROR_PROC_NOT_FOUND)
                  ? EXCEPTION_EXECUTE_HANDLER
                  : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}

// Dawn's device and graphics queue, when both belong to the adapter asked for.
bool dawn_device(const mp6up_init_desc* desc, void* dawnDevice, ComPtr<ID3D12Device>& device,
                 ComPtr<ID3D12CommandQueue>& queue) {
  const auto webgpuDevice = static_cast<WGPUDevice>(dawnDevice);
  device = dawn::native::d3d12::GetD3D12Device(webgpuDevice);
  queue = dawn::native::d3d12::GetD3D12CommandQueue(webgpuDevice);
  ComPtr<IUnknown> deviceIdentity, queueDeviceIdentity;
  if (!device || !queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
      FAILED(device.As(&deviceIdentity)) || FAILED(queue->GetDevice(IID_PPV_ARGS(&queueDeviceIdentity))) ||
      deviceIdentity.Get() != queueDeviceIdentity.Get()) {
    return false;
  }
  const LUID luid = device->GetAdapterLuid();
  return luid.LowPart == desc->luidLowPart && luid.HighPart == desc->luidHighPart;
}
#endif
} // namespace

extern "C" {
__declspec(dllexport) int mp6up_init(const mp6up_init_desc* desc) { return init_device(desc, {}, {}); }

#ifdef MP6UP_WITH_DAWN
__declspec(dllexport) int mp6up_init_dawn_queue(const mp6up_init_desc* desc, void* dawnDevice) {
  if (!desc || desc->abi != MP6UP_ABI || !dawnDevice || !bind_dawn_exports()) return 1;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  if (!dawn_device(desc, dawnDevice, device, queue)) return 2;
  return init_device(desc, std::move(device), std::move(queue));
}
#endif

__declspec(dllexport) uint32_t mp6up_supported(void) { return g_supported; }

__declspec(dllexport) const char* mp6up_backend_name(int backend) {
  return backend > 0 && backend < 4 ? g_names[backend].c_str() : "";
}

__declspec(dllexport) int mp6up_render_size(int backend, int quality, uint32_t ow, uint32_t oh, uint32_t* rw,
                                            uint32_t* rh) {
  if (!(g_supported & (1u << backend)) || !rw || !rh || !ow || !oh) return 1;
  bool ok = false;
  switch (backend) {
  case MP6UP_BACKEND_DLSS: ok = dlss::render_size(quality, ow, oh, rw, rh); break;
  case MP6UP_BACKEND_XESS: ok = xess::render_size(quality, ow, oh, rw, rh); break;
  case MP6UP_BACKEND_FSR: ok = fsr::render_size(quality, ow, oh, rw, rh); break;
  }
  return ok ? 0 : 2;
}

__declspec(dllexport) int mp6up_configure(mp6up_targets* t) {
  if (!t || !(g_supported & (1u << t->backend)) || !t->renderWidth || !t->outputWidth) return 1;
  wait_idle();
  g_configured = false;
  dlss::release();
  fsr::release();
  release_targets();
  const auto rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  if (!make_target(g_color, t->renderWidth, t->renderHeight, DXGI_FORMAT(t->colorFormat), rt, L"MP6 upscale color") ||
      !make_target(g_depth, t->renderWidth, t->renderHeight, DXGI_FORMAT_R32_FLOAT, rt, L"MP6 upscale depth") ||
      !make_target(g_motion, t->renderWidth, t->renderHeight, DXGI_FORMAT_R16G16_FLOAT, rt, L"MP6 upscale motion") ||
      !make_target(g_output, t->outputWidth, t->outputHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | rt, L"MP6 upscale output")) {
    release_targets();
    return 2;
  }
  g_config = *t;
  bool ok = false;
  switch (t->backend) {
  case MP6UP_BACKEND_DLSS: ok = dlss::configure(*t); break;
  case MP6UP_BACKEND_XESS: ok = xess::configure(*t); break;
  case MP6UP_BACKEND_FSR: ok = fsr::configure(*t); break;
  }
  if (!ok) {
    release_targets();
    return 3;
  }
  t->color = g_color.handle;
  t->depth = g_depth.handle;
  t->motion = g_motion.handle;
  t->output = g_output.handle;
  t->fence = g_fenceHandle;
  g_configured = true;
  logf(0, "%s configured: %ux%u -> %ux%u", g_names[t->backend].c_str(), t->renderWidth, t->renderHeight,
       t->outputWidth, t->outputHeight);
  return 0;
}

__declspec(dllexport) uint64_t mp6up_evaluate(const mp6up_eval* e) {
  if (!g_configured || !e) return 0;
  if (!g_sharedQueue) {
    if (ID3D12Fence* f = wait_fence(e->waitFence)) {
      g_queue->Wait(f, e->waitValue);
    }
  }
  auto* list = begin_list();
  constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  const auto states = {
      std::pair{g_color.resource.Get(), read},
      std::pair{g_depth.resource.Get(), read},
      std::pair{g_motion.resource.Get(), read},
      std::pair{g_output.resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
  };
  transition(list, states, false);
  bool ok = false;
  switch (g_config.backend) {
  case MP6UP_BACKEND_DLSS: ok = dlss::evaluate(list, *e); break;
  case MP6UP_BACKEND_XESS: ok = xess::evaluate(list, *e); break;
  case MP6UP_BACKEND_FSR: ok = fsr::evaluate(list, *e); break;
  }
  transition(list, states, true);
  const uint64_t value = submit_list();
  return ok ? value : 0;
}

__declspec(dllexport) void mp6up_shutdown(void) {
  wait_idle();
  dlss::shutdown();
  xess::shutdown();
  fsr::shutdown();
  release_targets();
  g_waitFences.clear();
  if (g_fenceHandle) CloseHandle(g_fenceHandle);
  g_fenceHandle = nullptr;
  if (g_fenceEvent) CloseHandle(g_fenceEvent);
  g_fenceEvent = nullptr;
  g_list.Reset();
  for (auto& a : g_allocators) a.Reset();
  g_fence.Reset();
  g_queue.Reset();
  g_device.Reset();
  g_supported = 0;
  g_configured = false;
  g_sharedQueue = false;
}
}
