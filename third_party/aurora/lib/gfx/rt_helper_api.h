/* [MP6] C ABI between Aurora and the MSVC-built Windows DXR helper. */
#ifndef MP6_RT_HELPER_API_H
#define MP6_RT_HELPER_API_H

#include "../../include/aurora/raytracing_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MP6RT_ABI 12 /* Adds the metallic-roughness material on each receiver. */
#define MP6RT_MAX_LIGHTS 8
#define MP6RT_MAX_WAIT_FENCES 8
#define MP6RT_MAX_TRIANGLES 1048576

typedef void (*mp6rt_log_fn)(int level, const char* message);

typedef struct mp6rt_init_desc {
  uint32_t abi;
  uint32_t luidLowPart;
  int32_t luidHighPart;
  mp6rt_log_fn log;
} mp6rt_init_desc;

typedef struct mp6rt_targets {
  uint32_t width, height;
  uint32_t withLighting; /* request the optional direct-lighting texture */
  /* Outputs are borrowed NT handles. Import them before the next configure or shutdown. */
  void* depth;      /* R32_FLOAT. Magnitude is hardware depth; sign bit marks a visible contact decal. */
  void* visibility; /* R8G8B8A8_UNORM, R = direct visibility, G = caster hit, B = ambient visibility */
  void* fence;      /* completion fence for the initialized helper context */
  void* lighting;   /* RGBA16_UINT. A bits 0..2 = receiver role, 3..15 = optional indirect light.
                     * Relit RGB: packed direct and ambient.
                     * For shadow-only and authored roles, R guides filtering and G marks a contact decal. */
} mp6rt_targets;

typedef struct mp6rt_wait_fence {
  /* Borrowed NT handle, opened synchronously in evaluate(). */
  void* handle;
  uint64_t value;
} mp6rt_wait_fence;

typedef struct mp6rt_evaluate_desc {
  /* Covers the latest depth write and any prior visibility or direct-lighting reads. */
  const mp6rt_wait_fence* waits;
  uint32_t waitCount;

  const mp6rt_triangle* triangles;
  uint32_t triangleCount;
  /* Optional, one ID per triangle. Zero focusCasterId disables hit reporting. */
  const uint32_t* triangleCasterIds;
  uint32_t focusCasterId;

  const mp6rt_light* lights;
  uint32_t lightCount;

  /* Row-major inverse of the GPU view-to-clip matrix, acting on column vectors.
   * Its input is (NDC x right, NDC y up, NDC z in [0, 1], 1). It must include
   * any depth reversal or subpixel camera jitter applied to the raster pass. */
  float inverseProjection[4][4];
  float viewportX, viewportY, viewportWidth, viewportHeight;
  float viewportMinDepth, viewportMaxDepth;
  uint32_t rectX, rectY, rectWidth, rectHeight;
  float clearDepth;
  float rayBias, maxDistance; /* view-space units */

  uint32_t effects; /* MP6RT_EFFECT_* flags. Each disabled visibility channel is 1. */
  float aoRadius, aoBias; /* view-space units */
  const mp6rt_receiver* triangleReceivers; /* one entry per triangle when eligible receivers are captured */

  /* Optional alpha-tested intersections and authored translucent casters. */
  const mp6rt_masked_triangle* triangleMasks; /* one entry per triangle */
  const mp6rt_opacity_mask* opacityMasks;
  uint32_t opacityMaskCount;
  const uint8_t* opacityTexels; /* tightly packed rows of 8-bit base mip alpha */
  uint32_t opacityTexelCount;
  const mp6rt_diffuse_block* diffuseBlocks;
  uint32_t diffuseBlockCount;
  const uint8_t* triangleGroups; /* one MP6RT_GEOMETRY_* role per triangle, or NULL for world */
  mp6rt_projector authoredProjector;

  /* ABI 10: one scene for every camera of a frame. The first job of the
   * frame brings the merged geometry, in its own view space ("scene space":
   * triangles, receiver normals, lights and the projector are all given
   * there). Each later job sets followPrevious and passes the same arrays:
   * it builds nothing and traces the first job's structure. */
  uint32_t sharedScene;
  uint32_t followPrevious;
  /* This camera's bit among MP6RT_CAMERA_OWNERS of the masked triangles.
   * A triangle with owner bits is hit only by the cameras named there. */
  uint32_t cameraBit;
  float sceneFromView[3][4]; /* this camera's view space to scene space (rigid) */
} mp6rt_evaluate_desc;

/* Calls are serialized. A zero init/configure result is success. */
typedef int (*PFN_mp6rt_init)(const mp6rt_init_desc* desc);
/* Optional startup on the caller's D3D12 queue. dawnDevice is a live D3D12
 * WGPUDevice from the paired Dawn runtime. The helper retains native COM refs. */
typedef int (*PFN_mp6rt_init_dawn_queue)(const mp6rt_init_desc* desc, void* dawnDevice);
typedef int (*PFN_mp6rt_configure)(mp6rt_targets* targets);
/* Submits GPU work and returns the visibility fence value, or zero on failure.
 * CPU data may be discarded after this call. */
typedef uint64_t (*PFN_mp6rt_evaluate)(const mp6rt_evaluate_desc* desc);
typedef void (*PFN_mp6rt_shutdown)(void);

/* Optional ABI 9 extension. Query after a failed configure/evaluate call.
 * READY permits a retry. TERMINAL means no more submissions are safe until
 * shutdown and reinitialization. A missing export gives no health information. */
enum {
  MP6RT_STATUS_READY = 0,
  MP6RT_STATUS_TERMINAL = 1,
};
typedef uint32_t (*PFN_mp6rt_get_status)(void);

/* Timing exports are optional for a helper with the matching rendering ABI. */
enum {
  MP6RT_TIMING_NO_RAYS = 0,
  MP6RT_TIMING_RECORDED = 1,
  MP6RT_TIMING_UNAVAILABLE = 2,
};
typedef struct mp6rt_timing {
  uint64_t accelerationTicks; /* BLAS/TLAS builds and updates, zero on reuse */
  uint64_t dispatchTicks; /* ray visibility, including any planar visibility grid */
  uint64_t ticksPerSecond; /* frequency of the helper's DIRECT command queue */
} mp6rt_timing;

/* Same rendering contract as evaluate(). timingStatus reports whether the
 * successful submission recorded timestamps, rendered only a clear, or
 * rendered rays without timestamps. Pass null to skip instrumentation. */
typedef uint64_t (*PFN_mp6rt_evaluate_timed)(const mp6rt_evaluate_desc* desc, uint32_t* timingStatus);
/* Optional ABI 9 extension. cameraKey distinguishes cameras sharing a viewport.
 * Zero keeps the viewport-only history. timingStatus may be null. */
typedef uint64_t (*PFN_mp6rt_evaluate_view)(const mp6rt_evaluate_desc* desc, uint32_t cameraKey,
                                          uint32_t* timingStatus);
/* Optional ABI 9 extension for a helper running on the caller's queue
 * (init_dawn_queue). The helper records its command list, then calls gate on
 * the calling thread and submits only after gate returns zero. A nonzero
 * result abandons the job and evaluate returns zero. This lets the caller
 * finish and submit its own earlier commands on another thread while the
 * helper records. desc->waits is ignored. */
typedef int (*mp6rt_gate_fn)(void* context);
typedef uint64_t (*PFN_mp6rt_evaluate_gated)(const mp6rt_evaluate_desc* desc, uint32_t cameraKey,
                                           uint32_t* timingStatus, mp6rt_gate_fn gate, void* gateContext);
/* Optional ABI 9 extension for a helper running on the caller's queue.
 * record_view does everything evaluate_view does except submitting: the job's
 * command list waits, in order, for flush. Up to MP6RT_MAX_PENDING jobs can
 * wait at once; a further one fails with zero. flush submits them with one
 * queue call and returns the fence value of the last one (zero when nothing
 * was pending or the submission failed). A recorded job is always submitted:
 * by flush, or ahead of the next evaluate, configure or shutdown.
 * desc->waits is ignored. */
#define MP6RT_MAX_PENDING 7
typedef uint64_t (*PFN_mp6rt_record_view)(const mp6rt_evaluate_desc* desc, uint32_t cameraKey,
                                        uint32_t* timingStatus);
typedef uint64_t (*PFN_mp6rt_flush)(void);
/* No CPU wait. Given the returned fence value of a recorded timed submission,
 * returns 1 for a result, 0 while pending, or -1 for an unavailable result
 * (failed readback, device loss, or expired from the bounded cache). */
typedef int (*PFN_mp6rt_get_timing)(uint64_t value, mp6rt_timing* timing);

#ifdef __cplusplus
}
#endif

#endif
