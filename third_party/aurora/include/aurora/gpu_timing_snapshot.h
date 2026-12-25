#pragma once

#include <aurora/aurora.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Request-time statistics from one worker-owned history ring (up to 120 frames).
// stats retains AuroraGpuStats status/count/dropped semantics: a clean complete
// window requires status == 2, sampleCount == 120 and droppedFrames == 0.
// droppedFrames is cumulative for this enabled generation, not reset by requests.
// span is first-to-last GPU timestamps, not submission/presentation wall time.
// AO sums timestamped passes named exactly "GTAO" or prefixed "AO "/"XeGTAO ".
// It excludes integrated EFB composite, generic Depth snapshot, copies and the
// between-pass residual; it is NOT complete AO cost. Percentiles use this sum,
// never the sum of per-pass percentiles. p95 uses the nearest-rank convention.
typedef struct AuroraGpuTimingSnapshot {
  uint64_t requestId, generation;
  AuroraGpuStats stats;
  double spanMedianMs, spanP95Ms, betweenMedianMs, betweenP95Ms;
  double aoAverageMs, aoMaxMs, aoMedianMs, aoP95Ms;
} AuroraGpuTimingSnapshot;

// Thread-safe, asynchronous, latest request wins. A nonzero monotonically
// increasing ID queues CPU aggregation at a frame boundary; 0 means unavailable
// (unsupported, disabled, Tracy, or exhausted IDs). Never waits for GPU readback.
// Generation changes, shutdown, failed readback and collapsed pass inventories
// invalidate results. Callers must bound polling; a cancelled ID never completes.
uint64_t aurora_gpu_timing_snapshot_request(void);

// True only for a completed latest ID in the current enabled generation. On
// false, *out is zeroed if nonnull; false also covers pending/cancelled requests.
bool aurora_gpu_timing_snapshot_read(uint64_t requestId, AuroraGpuTimingSnapshot* out);

#define AURORA_GPU_CAPTURE_ROWS 32
#define AURORA_GPU_CAPTURE_PASSES 256

typedef struct {
  char name[64];
  double ms;
} AuroraGpuFrameTimingRow;

typedef struct {
  uint64_t frameSeq;
  double spanMs, betweenMs;
  // Measured on the native DXR queue. Durations require all attempts measured.
  double dxrAccelerationMs, dxrDispatchMs;
  uint32_t dxrMeasured, dxrExpected;
  uint32_t rowCount;
  AuroraGpuFrameTimingRow rows[AURORA_GPU_CAPTURE_ROWS];
} AuroraGpuFrameTiming;

typedef struct {
  char name[64];
  uint64_t offsetNs, durationNs;
} AuroraGpuPassInterval;

typedef struct {
  uint64_t firstGpuNs; // WebGPU device clock, independent of the host clock.
  uint32_t passCount;
  AuroraGpuPassInterval passes[AURORA_GPU_CAPTURE_PASSES];
} AuroraGpuPassTimeline;

typedef enum {
  AURORA_GPU_CAPTURE_UNSUPPORTED = 0,
  AURORA_GPU_CAPTURE_COLLECTING = 1,
  AURORA_GPU_CAPTURE_READY = 2,
  AURORA_GPU_CAPTURE_FAILED = 3,
  AURORA_GPU_CAPTURE_DISABLED = 4,
} AuroraGpuCaptureStatus;

// An independent opt-in for per-frame capture. Toggling clears the stream and
// invalidates older readbacks without affecting the live GPU statistics.
void aurora_gpu_capture_set_enabled(bool enabled);

// Opt into individual pass intervals for new frames in the capture stream.
// Leaves summary capture, previously submitted frames and the live panel alone.
void aurora_gpu_capture_set_pass_intervals(bool enabled);

// Unsupported includes Tracy builds and devices without timestamp queries.
// Failed indicates an invalid timestamp range or a failed map in this capture.
// Valid frames can still be drained after a failure.
AuroraGpuCaptureStatus aurora_gpu_capture_status(void);

// Drains up to capacity completed frames, which can arrive out of sequence.
// Only nonzero pass durations are emitted. A repeated label is summed within
// the frame. spanMs covers first-to-last pass timestamps and betweenMs is the
// part of that span outside their union. Every timing comes from GPU queries.
// dropped, when supplied, receives the cumulative count for this capture,
// including busy buffers and frames exceeding the pass or label limits.
// A null out or zero capacity only reads the drop count. Callers can drain
// while capture is enabled without waiting for GPU completion.
size_t aurora_gpu_capture_drain(AuroraGpuFrameTiming* out, size_t capacity, uint32_t* dropped);

// Drains one frame and its optional device-clock timeline together. A frame
// recorded without interval capture has passCount == 0. A null timeline skips
// the interval copy. The capture drop count has the same semantics as above.
bool aurora_gpu_capture_drain_frame(AuroraGpuFrameTiming* out, AuroraGpuPassTimeline* timeline, uint32_t* dropped);

#ifdef __cplusplus
}
#endif
