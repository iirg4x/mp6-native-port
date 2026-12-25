/* [MP6] C ABI between Aurora and mp6_upscale.dll, the Windows helper that runs
 * the vendor temporal upscalers (NVIDIA DLSS, Intel XeSS, AMD FSR).
 *
 * The game is built with a MinGW-ABI compiler, which can link neither Dawn's
 * C++ native API nor NVIDIA's MSVC static library, so the vendor SDKs live in
 * a separate MSVC-built DLL with this plain C surface. The helper opens its
 * own D3D12 device on the adapter Dawn uses and owns every texture the
 * upscaler touches; Aurora imports them into Dawn through NT shared handles,
 * and the two queues order their work with shared fences:
 *
 *   Dawn writes color/depth/motion -> EndAccess fence (waitFence, waitValue)
 *   helper waits on it, records the upscaler, signals its own fence
 *   Dawn waits on that value (BeginAccess) before it reads the output.
 *
 * When Dawn runs on D3D12 the helper is given Dawn's own device and graphics
 * queue instead (mp6up_init_dawn_queue). Its lists then run in submission
 * order with Dawn's: no fence is waited on by either side, and the GPU does
 * not switch between two devices twice a frame.
 *
 * Every resource is created ALLOW_SIMULTANEOUS_ACCESS and handed back in the
 * COMMON state, the state Dawn expects at the start and end of an access.
 * All calls come from one thread (Aurora's render worker). */
#ifndef MP6_UPSCALE_HELPER_API_H
#define MP6_UPSCALE_HELPER_API_H

#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MP6UP_ABI 1

enum {
  MP6UP_BACKEND_DLSS = 1,
  MP6UP_BACKEND_XESS = 2,
  MP6UP_BACKEND_FSR = 3,
};

/* Backend-neutral quality ladder; each backend maps it to its own modes. */
enum {
  MP6UP_QUALITY_NATIVE = 0, /* DLAA, XeSS Native AA, FSR Native AA */
  MP6UP_QUALITY_ULTRA_QUALITY = 1,
  MP6UP_QUALITY_QUALITY = 2,
  MP6UP_QUALITY_BALANCED = 3,
  MP6UP_QUALITY_PERFORMANCE = 4,
  MP6UP_QUALITY_ULTRA_PERFORMANCE = 5,
};

typedef void (*mp6up_log_fn)(int level /* 0 info, 1 warning, 2 error */, const char* message);

typedef struct {
  uint32_t abi;           /* MP6UP_ABI */
  uint32_t luidLowPart;   /* adapter Dawn uses */
  int32_t luidHighPart;
  const wchar_t* dataPath; /* writable folder for vendor logs (may be NULL) */
  mp6up_log_fn log;
} mp6up_init_desc;

typedef struct {
  int backend;
  int quality;
  uint32_t renderWidth, renderHeight; /* color/depth/motion size */
  uint32_t outputWidth, outputHeight;
  uint32_t colorFormat;               /* DXGI_FORMAT of the color input */
  int depthInverted;                  /* 1 = reversed Z (near 1, far 0) */
  /* out: NT handles owned by the helper, valid until the next configure or
   * shutdown. Import them; do not close them. */
  void* color;  /* colorFormat, render size, render target + shader read */
  void* depth;  /* R32_FLOAT, render size, render target + shader read */
  void* motion; /* R16G16_FLOAT, render size: previous minus current
                   position in UV units of the render target */
  void* output; /* R8G8B8A8_UNORM, output size, unordered access + read */
  void* fence;  /* the helper's fence (D3D12_FENCE_FLAG_SHARED) */
} mp6up_targets;

typedef struct {
  void* waitFence;   /* NT handle of a fence the helper waits on first
                        (ignored on Dawn's queue) */
  uint64_t waitValue;
  float jitterX, jitterY; /* render pixels the projection moved the image by
                             (x right, y down), each within [-0.5, 0.5] */
  int reset;              /* drop history: camera cut, scene change */
  float frameTimeMs;
} mp6up_eval;

/* 0 on success. Opens the device and probes every SDK whose DLL is present. */
typedef int (*PFN_mp6up_init)(const mp6up_init_desc* desc);
/* Optional export. The same, on the D3D12 device and graphics queue of a
 * Dawn WGPUDevice (the helper must be built against that Dawn). */
typedef int (*PFN_mp6up_init_dawn_queue)(const mp6up_init_desc* desc, void* dawnDevice);
/* Bitmask of (1 << backend) for backends that can run on this adapter. */
typedef uint32_t (*PFN_mp6up_supported)(void);
/* Name and version of a backend, e.g. "DLSS 310.9.16"; "" when unsupported. */
typedef const char* (*PFN_mp6up_backend_name)(int backend);
/* Recommended render size for an output size. 0 on success. */
typedef int (*PFN_mp6up_render_size)(int backend, int quality, uint32_t outputWidth, uint32_t outputHeight,
                                     uint32_t* renderWidth, uint32_t* renderHeight);
/* (Re)creates the upscaler and its textures. Waits for the helper's queue to
 * go idle first. 0 on success. */
typedef int (*PFN_mp6up_configure)(mp6up_targets* targets);
/* Records and submits one upscale. Returns the value the helper's fence
 * reaches when the output is written, or 0 on failure. */
typedef uint64_t (*PFN_mp6up_evaluate)(const mp6up_eval* eval);
typedef void (*PFN_mp6up_shutdown)(void);

#ifdef __cplusplus
}
#endif

#endif
