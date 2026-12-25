#ifndef AURORA_AURORA_H
#define AURORA_AURORA_H

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>

extern "C" {
#else
#include "stdbool.h"
#include "stddef.h"
#include "stdint.h"
#endif

typedef enum {
  SAMPLER_BILINEAR,
  SAMPLER_AREA,
} AuroraSampler;

/* Anti-Aliasing P2 (aurora-patches/0017): post-process AA applied in the
 * present resample pass over the resolved image. Live -- toggled at runtime
 * via aurora_set_post_aa without a restart (unlike AuroraConfig.msaa/ssaa,
 * which are aurora_initialize-time). */
typedef enum {
  AURORA_POST_AA_NONE,
  AURORA_POST_AA_FXAA,
} AuroraPostAA;

/* [MP6] Upscalers. FSR 1 is a spatial pass that runs everywhere; DLSS, XeSS
 * and FSR (3.1, or 4 on RDNA 4) are temporal and need Windows D3D12 plus
 * mp6_upscale.dll and the vendor DLLs beside the game. */
typedef enum {
  AURORA_UPSCALER_NONE = 0,
  AURORA_UPSCALER_FSR1 = 1,
  AURORA_UPSCALER_DLSS = 2,
  AURORA_UPSCALER_XESS = 3,
  AURORA_UPSCALER_FSR = 4,
} AuroraUpscaler;

/* Native renders at full resolution and only anti-aliases (DLAA, XeSS Native
 * AA, FSR Native AA). Each upscaler uses its own vendor's ratio per step. */
typedef enum {
  AURORA_UPSCALE_NATIVE = 0,
  AURORA_UPSCALE_ULTRA_QUALITY = 1,
  AURORA_UPSCALE_QUALITY = 2,
  AURORA_UPSCALE_BALANCED = 3,
  AURORA_UPSCALE_PERFORMANCE = 4,
  AURORA_UPSCALE_ULTRA_PERFORMANCE = 5,
} AuroraUpscaleQuality;

typedef enum {
  BACKEND_AUTO,
  BACKEND_D3D11,
  BACKEND_D3D12,
  BACKEND_METAL,
  BACKEND_VULKAN,
  BACKEND_OPENGL,
  BACKEND_OPENGLES,
  BACKEND_WEBGPU,
  BACKEND_NULL,
} AuroraBackend;

typedef enum {
  LOG_DEBUG,
  LOG_INFO,
  LOG_WARNING,
  LOG_ERROR,
  LOG_FATAL,
} AuroraLogLevel;

typedef struct {
  int32_t x;
  int32_t y;
} AuroraWindowPos;

typedef struct {
  uint32_t width;
  uint32_t height;

  /**
   * Width of the main GX framebuffer.
   */
  uint32_t fb_width;

  /**
   * Height of the main GX framebuffer.
   */
  uint32_t fb_height;

  /**
   * The size of the framebuffer used to present to the operating system.
   * May differ from fb_width if Aurora is instructed to force an aspect ratio or resolution configuration.
   */
  uint32_t native_fb_width;

  /**
   * The size of the framebuffer used to present to the operating system.
   * May differ from fb_height if Aurora is instructed to force an aspect ratio or resolution configuration.
   */
  uint32_t native_fb_height;
  float scale;
} AuroraWindowSize;

typedef struct SDL_Window SDL_Window;
typedef struct AuroraEvent AuroraEvent;

typedef void (*AuroraLogCallback)(AuroraLogLevel level, const char* module, const char* message, unsigned int len);
typedef void (*AuroraImGuiInitCallback)(const AuroraWindowSize* size);

#define MEM1_DEFAULT_SIZE (24 * 1024 * 1024)
#define ARAM_DEFAULT_SIZE (16 * 1024 * 1024)

typedef struct {
  const char* appName;
  const char* userPath;
  const char* cachePath;
  const char* resourcesPath;
  AuroraBackend desiredBackend;
  uint32_t msaa;
  /* Anti-Aliasing P3 (aurora-patches/0018): SSAA supersampling factor for the
   * content framebuffer (the surface stays native; aurora's present-resample
   * pass downsamples). 0 or <=1 = off/native (byte-identical). Read once at
   * aurora_initialize, so it is restart-pending like msaa. Desktop-only: the
   * scaling is compiled out under __ANDROID__ (the port never sends >1 there
   * either). Clamped to the device maxTextureDimension2D. */
  float ssaa;
  uint16_t maxTextureAnisotropy;
  bool vsync;
  bool startFullscreen;
  bool allowJoystickBackgroundEvents;
  bool pauseOnFocusLost;
  bool allowTextureDumps;
  bool allowCpuAdapter;
  int32_t windowPosX;
  int32_t windowPosY;
  uint32_t windowWidth;
  uint32_t windowHeight;
  void* iconRGBA8;
  uint32_t iconWidth;
  uint32_t iconHeight;
  AuroraLogCallback logCallback;
  AuroraLogLevel logLevel;
  AuroraImGuiInitCallback imGuiInitCallback;

  /*
   * The size of the GameCube's main memory, or MEM1 on the Wii.
   * Note that it will not be allocated at the exact 0x80000000 address, as that cannot be guaranteed.
   * This can be set to 0 to disable allocating this region.
   */
  uint32_t mem1Size;

  /*
   * The size of the GameCube's ARAM, or MEM2 on the Wii.
   * This can be set to 0 to disable allocating this region.
   */
  uint32_t mem2Size;
} AuroraConfig;

typedef struct {
  AuroraBackend backend;
  const char* userPath;
  const char* cachePath;
  SDL_Window* window;
  AuroraWindowSize windowSize;
} AuroraInfo;

AuroraInfo aurora_initialize(int argc, char* argv[], const AuroraConfig* config);

/* Query the negotiated device and surface after initialization, on the render thread. */
typedef struct {
  uint32_t maxTextureDimension2D;
  const char* presentMode;
} AuroraSurfaceInfo;
AuroraSurfaceInfo aurora_get_surface_info(void);
void aurora_shutdown();
const AuroraEvent* aurora_update();
bool aurora_begin_frame();
/* Re-record a visible native raster frame for this pending display recovery. */
bool aurora_begin_frame_with_output_recovery(uint64_t generation);
/* A pending recovery is cleared only after its tagged native surface present. */
uint64_t aurora_frame_output_recovery_pending(void);
uint64_t aurora_request_frame_output_recovery(void);
bool aurora_has_presented_frame(void);
/* [MP6] Successful surface presents while counting is active. */
uint64_t aurora_presented_frames(void);
#if defined(__ANDROID__) && defined(AURORA_PLAYER_BUILD)
/* Off at startup. The overlay owns the counting interval. */
void aurora_set_present_counting(bool enabled);
#endif
/* [MP6] Why the last aurora_begin_frame() returned false (static string). */
const char* aurora_begin_frame_fail_reason();
bool aurora_try_begin_frame();
/* [MP6] The window can show a frame now: it has a surface to present to and
 * is not paused (an Android activity in the background, a hidden window). */
bool aurora_can_present(void);
#if !defined(__ANDROID__) || !defined(AURORA_PLAYER_BUILD)
/* [MP6] Refused in-between frames so far, by what the renderer was missing:
 * [0] a frame slot, [1] room in the worker's queue, [2] a mapped upload buffer. */
void aurora_replay_refusals(uint32_t out[3]);
#endif
/* Replay preflight: 1 ready, 0 resource pressure, -1 not presentable.
 * The timeout is surplus before the caller's absolute simulation deadline.
 * Does not reserve a frame, pump input, or start UI/GX recording. */
int aurora_wait_replay_ready(uint64_t maxWaitNs);
/* [MP6] As aurora_wait_replay_ready, leaving `keep` frames' worth of frame
 * slots and upload buffers free for the frames that must follow (the next
 * game step's own). */
int aurora_wait_replay_ready_keep(uint64_t maxWaitNs, int keep);
/* [MP6] The renderer can take `frames` more frames now without waiting. */
bool aurora_renderer_room(int frames);
/* [MP6] How many frames may exist at once: the one being recorded plus those
 * handed to the render worker and not finished. 2 (the default) keeps the
 * game thread one frame ahead; more lets it queue frames, which the renderer
 * then draws while the game thread is busy. Clamped to what the platform has. */
void aurora_set_frames_ahead(int frames);
void aurora_end_frame();

void aurora_set_log_level(AuroraLogLevel level);
// Live, asynchronous GPU timestamps. Unsupported backends return status 0;
// status 1 is collecting, 2 is ready, 3 indicates a failed readback.
// Times are milliseconds over the last sampleCount completed frames.
// gpuSpan covers the first-to-last timed pass, not CPU/swapchain waits.
#define AURORA_GPU_STAT_ROWS 32
typedef struct {
  char name[64];
  double averageMs;
  double maxMs;
} AuroraGpuStatRow;
typedef struct {
  uint32_t status;
  uint32_t sampleCount;
  uint32_t rowCount;
  uint32_t droppedFrames;
  double spanAverageMs;
  double spanMaxMs;
  double betweenAverageMs;
  double betweenMaxMs;
  AuroraGpuStatRow rows[AURORA_GPU_STAT_ROWS];
} AuroraGpuStats;
void aurora_gpu_stats_set_enabled(bool enabled);
void aurora_gpu_stats_read(AuroraGpuStats* out);
void aurora_set_pause_on_focus_lost(bool value);
void aurora_set_background_input(bool value);
void aurora_set_resampler(AuroraSampler sampler);
/* [MP6] Render scale (compat/aurora/windows/0007): content framebuffer at
 * scale x the window size, upscaled at present. 0.25..1; 1 = native. Call
 * between frames; the framebuffer is rebuilt immediately. */
void aurora_set_render_scale(float scale);
/* [MP6] Hidden frame (compat/aurora/windows/0008): call before the frame's
 * aurora_begin_frame()/aurora_try_begin_frame(). That frame is recorded as
 * usual (texture uploads, GX copies and every pass whose output is read run)
 * but render passes nothing reads are dropped and no surface image is
 * acquired or presented. One-shot; used by Unlocked FPS smooth mode, which
 * shows the real tick frame through the replay presented right after it. */
void aurora_hide_next_frame(void);
/* [MP6] 1 while the frame being recorded is a hidden one (see above). */
int aurora_frame_hidden(void);
/* [MP6] Held frame: call before the frame's aurora_begin_frame(). That frame
 * is rendered in full, but its finished image is kept instead of presented;
 * aurora_present_held_frame() presents it, once (1 if one was waiting), after
 * the frames already handed over and no sooner than atNs on the steady clock
 * (0 = at once; the renderer waits at most 1.5 ms for it). One-shot, and
 * never a replay's frame. Returns 0, and changes nothing, where a frame cannot
 * be held (HDR output, the web). Used by Unlocked FPS smooth mode: the tick
 * frame is the last of its tick's frames to be shown, and keeping it costs
 * less than drawing it again. */
int aurora_hold_next_frame(void);
int aurora_present_held_frame(int64_t atNs);
/* [MP6] Two frames can be held at once; aurora_present_held_frame presents the
 * oldest. aurora_discard_held_frame drops the oldest unpresented (1 if one was
 * waiting). */
int aurora_discard_held_frame(void);
/* [MP6] Of the last hidden or held frame's draws, the share recorded before its
 * last read of the EFB (a texture copy), in thousandths: what a hidden frame
 * renders anyway. 0 when it read nothing. */
uint32_t aurora_tick_frame_read_milli(void);
/* [MP6] 1 while the frames recorded accumulate history over each other (a
 * temporal upscaler or anti-aliasing): they must be drawn in the order shown. */
int aurora_temporal_upscaling(void);
/* [MP6] How long a presented frame takes from aurora_end_frame() to its
 * present, as a running average in nanoseconds (0 before the first). */
int64_t aurora_present_latency_ns(void);
/* [MP6] The UI of a host whose frames are recorded by another thread than the
 * one that runs its UI code. While on, aurora_begin_frame/aurora_end_frame
 * leave Dear ImGui alone: the UI thread calls aurora_ui_new_frame() before
 * its UI code and aurora_ui_freeze() after it, and every frame recorded
 * meanwhile draws the last frozen one. RmlUi is updated and recorded only
 * into the frame that follows aurora_ui_record_next() (call it while the UI
 * thread is not touching its documents) and shown from that until the next. */
void aurora_ui_external(int on);
void aurora_ui_new_frame(void);
void aurora_ui_freeze(void);
void aurora_ui_record_next(void);
/* While the UI is external: record RmlUi into every frame, not only the ones
 * asked for (an open menu follows the display). The UI's owner then touches
 * it only while no frame is being recorded. */
void aurora_ui_record_every(int on);
int aurora_ui_recorded_every(void);
/* The frame being recorded will be shown this many nanoseconds from now. A UI
 * recorded into it animates to that time, so its motion is even on the
 * display although frames are built ahead of it and in bunches. One frame
 * only; without it the UI animates to the time of recording. */
void aurora_ui_frame_shown_in(int64_t ns);
/* [MP6] Debug: the next frame that is shown is also composed into a texture
 * (game picture, RmlUi layer, touch UI: what the surface gets) and written to
 * `path`: "MP6S", width, height, format (0 BGRA8, 1 RGBA8) as four uint32,
 * then width * height * 4 bytes. Stalls that frame for the readback. */
void aurora_capture_next_frame(const char* path);
/* [MP6] Diagnostic: every 120th frame, a report on stderr of how many draws
 * put no sample on their target (0 off, 1 on, 2 also checks the draws the
 * frustum test rejected). The same as MP6_DRAW_VISIBILITY, at run time. */
void aurora_gx_draw_visibility(int mode);
/* [MP6] While set, drawing never reads texture or palette data from the
 * host's memory: a texture not yet uploaded (or changed since) is drawn from
 * what is already on the GPU, or not at all. For frames decoded while the
 * host's own thread may be rewriting that memory. */
void aurora_gx_forbid_host_reads(int forbid);
/* [MP6] Binds that wanted host memory while reading it was forbidden, so far. */
uint64_t aurora_gx_host_read_skips(void);
/* [MP6] The arrays the decoder has bound now: up to max, how many written. */
uint32_t aurora_gx_bound_arrays(const void** data, uint32_t* size, uint32_t max);
/* [MP6] Texture prefetch for a recorded stream that will be decoded while the
 * host may rewrite its memory (reads forbidden then). While the host is
 * stopped: begin, then the stream's commands in order (each whole command;
 * texture state, TLUT loads, draws and the destroy commands are looked at,
 * the rest ignored), then end. Every texture and TLUT a draw may sample that
 * the decoder would have to read from host memory is converted now.
 * end: 0 when the stream destroys a texture object part way (what it draws
 * after that cannot be read ahead: decode it while the host is stopped);
 * resolved = slot resolves done. */
void aurora_gx_prefetch_begin(void);
void aurora_gx_prefetch_command(const uint8_t* cmd, uint32_t size);
int aurora_gx_prefetch_end(uint32_t* resolved);
/* [MP6] When the render worker is expected to have presented every frame
 * already handed to it (steady clock), from the number still with it and the
 * time one takes; 0 while it has none. A frame ended before then waits. */
int64_t aurora_present_free_ns(void);
/* [MP6] Present log for frame-pacing measurement. Every aurora_end_frame()
 * gets a sequence number (aurora_end_frame_seq() returns the last one). Once
 * aurora_present_log_drain() has been called, the render worker records
 * (seq, steady-clock ns) right after each successful surface present; drain
 * returns how many entries it wrote. Never called = nothing is recorded.
 * Native only: the web build has no surface present call to time, so its log
 * stays empty. */
uint64_t aurora_end_frame_seq(void);
int aurora_present_log_drain(uint64_t* seqs, int64_t* presentNs, int max);
/* [MP6] Opt-in timing stream. Control and drain on the game thread. Each
 * record uses the steady clock and the sequence of its aurora_end_frame().
 * Worker elapsed time spans the worker's begin-frame task through submit
 * and any immediate present. It may include time waiting for recorded
 * commands. A deferred held-frame present emits a separate record with
 * zero worker timestamps. A zero present timestamp indicates no successful
 * native surface present in the record.
 * Stopping leaves completed records available to drain. Starting again
 * discards previous-session data and excludes frames admitted earlier.
 * Drain reads up to max records without waiting for the worker. */
typedef struct {
  uint64_t seq;
  int64_t workerStartNs;
  int64_t workerEndNs;
  int64_t presentNs;
  /* [MP6] The surface image's acquisition (GetCurrentTexture) and the
   * Present call, on the same clock; 0 when the record has none. A FIFO
   * swapchain with every image queued for the display makes the acquisition
   * wait for a refresh. */
  int64_t acquireStartNs;
  int64_t acquireEndNs;
  int64_t presentCallNs;
} AuroraFrameTiming;
void aurora_frame_timing_capture(bool enabled);
int aurora_frame_timing_drain(AuroraFrameTiming* out, int max);
/* Like drain, also returning the draw commands encoded for each event.
 * A later held-frame present may contribute more draws to the same seq.
 * UINT32_MAX means a draw count is unavailable. encodedDraws may be null. */
int aurora_frame_timing_drain_draws(AuroraFrameTiming* out, uint32_t* encodedDraws, int max);
/* Events omitted because the timing buffer filled in the current session. */
uint64_t aurora_frame_timing_dropped(void);
/* Anti-Aliasing P2 (aurora-patches/0017): live post-process AA select (FXAA).
 * Clones aurora_set_resampler -- applies immediately, no restart. */
void aurora_set_post_aa(AuroraPostAA mode);
/* [MP6] Per-pixel lighting: lit GX color channels evaluate the lighting
 * equation per fragment from interpolated position and normal instead of per
 * vertex. Off (the default) is the original per-vertex result. Applies to
 * draws after the call; pipelines for the other mode build on first use. */
void aurora_set_per_pixel_lighting(bool enabled);
bool aurora_per_pixel_lighting(void);
/* [MP6] Upscalers (see AuroraUpscaler). Bit (1 << AuroraUpscaler) per
 * upscaler this device can run; the temporal ones appear once their probe
 * (started at GPU init, off the main thread) has finished. */
uint32_t aurora_upscalers_supported(void);
/* Vendor name and version, e.g. "DLSS 310.9.16"; "" when unsupported. */
const char* aurora_upscaler_name(AuroraUpscaler kind);
/* Applies between frames and changes the render resolution. The caller turns
 * MSAA/SSAA/FXAA off first: a temporal upscaler only runs on a single-sample
 * EFB. AURORA_UPSCALER_NONE restores full resolution. */
void aurora_set_upscaler(AuroraUpscaler kind, AuroraUpscaleQuality quality);
/* Drop the temporal history at the next frame (camera cut, scene change). */
void aurora_upscaler_reset(void);
/* True when the active renderer supports hardware ray-traced shadows. */
bool aurora_rt_shadows_supported(void);
/* True when the active renderer supports hardware ray-traced AO. */
bool aurora_rt_ao_supported(void);
/* [MP6] Texture filtering, live (lib/gfx/tex_upscale.hpp). anisotropy: 1 =
 * the game's own filtering, 2/4/8/16 = anisotropic filtering on 3D draws,
 * with generated mipmaps for textures that have none. upscale2d: 1 = off,
 * 2..4 = draw textures in 2D (orthographic) draws from an xBR-upscaled copy
 * of that factor. Any thread. */
void aurora_set_texture_filtering(uint32_t anisotropy, uint32_t upscale2d);
/* [MP6] Bloom in the present pass, after any upscaler: 0 Off (the picture is
 * untouched), 1 Subtle, 2 Strong. Highlights that bloom pushes past white roll
 * off smoothly instead of clipping. Live, any thread. */
void aurora_set_bloom(int level);
/* [MP6] Which bloom chain is built: -1 the platform's own (Android: RGBA16Float
 * nine-tap; elsewhere RGB10A2 four-tap), 0 RGB10A2 four-tap, 1 RGBA16Float
 * nine-tap. The picture is the same to within one 8-bit level. Live, any
 * thread. */
void aurora_set_bloom_chain(int chain);
/* [MP6] EFB draws write motion vectors (gfx::EncoderTaskContext::motion) even
 * without a temporal upscaler, for the port's motion blur. Single-sample EFB
 * only; applies from the next frame. */
void aurora_set_motion_vectors(int enabled);
/* [MP6] HDR output: 1 when the window's display has HDR on and the swapchain
 * can present it (Windows only for now). aurora_set_hdr: live, any thread;
 * it has no effect while unsupported. */
int aurora_hdr_supported(void);
void aurora_set_hdr(int enabled);
/* [MP6] The game released [begin, end): a heap block, or a whole heap being
 * set up again. Texture and palette conversions read from there are dropped
 * at the end of the frame. Any thread. */
void aurora_texture_sources_released(const void* begin, const void* end);
/* [MP6] The game wrote [begin, end) for the GPU (a DCFlushRange/DCStoreRange).
 * Texture and palette conversions read from there are checked against the
 * new bytes at their next draw. Any thread. */
void aurora_texture_sources_written(const void* begin, const void* end);
/* [MP6] New bytes landed in [begin, end) (a disc read, an ARAM copy; releases
 * and writes above include it): GXInitTexObj fingerprints remembered there
 * are taken again. Any thread. */
void aurora_texture_fingerprint_forget(const void* begin, const void* end);

AuroraBackend aurora_get_backend();
const AuroraBackend* aurora_get_available_backends(size_t* count);

#ifdef __cplusplus
}
#endif

#endif
