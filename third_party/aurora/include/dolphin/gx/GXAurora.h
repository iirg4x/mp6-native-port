#ifndef DOLPHIN_GXAURORA_H
#define DOLPHIN_GXAURORA_H

#include <dolphin/types.h>
#include <aurora/gx_water.h>

#if __cplusplus
extern "C" {
#endif

//
// Subcommands for GX_AURORA.
//

/**
 * Sets the actual render viewport in native framebuffer coordinates.
 * Must be followed by six f32 values: left, top, width, height, nearz, farz.
 */
#define GX_AURORA_LOAD_VIEWPORT_RENDER 0x0001

/**
 * Sets the actual render scissor in native framebuffer coordinates.
 * Must be followed by four u32 values: left, top, width, height.
 */
#define GX_AURORA_LOAD_SCISSOR_RENDER 0x0002

/**
 * Loads a full 4x4 projection matrix, bypassing GXSetProjection's 6-parameter
 * hardware encoding. Must be followed by sixteen f32 values in row-major order.
 */
#define GX_AURORA_LOAD_PROJECTION_FULL 0x0003

/**
 * Aurora equivalent of CP_REG_ARRAYBASE_ID: sets the base address and size of a vertex array.
 * This command must be followed by a 64-bit memory address, 32-bit size, and 1-byte little-endian flag.
 * The index of the vertex array is given by the lowest 4 bits of the command ID,
 * e.g. writing GX_AURORA_LOAD_ARRAYBASE + 5 will set the vertex array for the sixth vertex attribute.
 * To set strides, use the normal CP_REG_ARRAYSTRIDE_ID register.
 */
#define GX_AURORA_LOAD_ARRAYBASE 0x0010

/**
 * Pushes a debug group to the backend graphics API. These may show in debugging tools such as RenderDoc.
 * Must be followed by a u16 string length and that many UTF-8 characters (no null terminator required).
 * It is considered an error to have unpopped debug groups at the end of the frame. They will be automatically cleared.
 */
#define GX_AURORA_DEBUG_GROUP_PUSH 0x0020

/**
 * Pops a previously pushed debug group.
 * Followed by nothing.
 */
#define GX_AURORA_DEBUG_GROUP_POP 0x0021

/**
 * Sends a debug marker to the backend graphics API.
 * Must be followed by a u16 string length and that many UTF-8 characters (no null terminator required).
 */
#define GX_AURORA_DEBUG_MARKER_INSERT 0x0022

#define GX_AURORA_LOAD_TEXOBJ 0x0030

#define GX_AURORA_LOAD_TLUT 0x0031

#define GX_AURORA_DESTROY_TEXOBJ 0x0032

#define GX_AURORA_DESTROY_TLUT 0x0033

#define GX_AURORA_DESTROY_COPY_TEX 0x0034

#define GX_AURORA_LOAD_COPY_SRC 0x0035

#define GX_AURORA_LOAD_COPY_DST 0x0036

#define GX_AURORA_LOAD_COPY_DEST 0x0037

#define GX_AURORA_REQUEST_DEPTH_SNAPSHOT 0x0038

#define GX_AURORA_BEGIN_OFFSCREEN 0x0039

#define GX_AURORA_END_OFFSCREEN 0x003A

/**
 * Enables/disables renderer-generated mip chains for subsequent GXCopyTex
 * resolves. Must be followed by one u8 (0 = off, nonzero = on). Sticky state,
 * default off; while on, each resolved copy texture is created with a full
 * mip chain that is regenerated (downsample blit chain) after every resolve,
 * and GX_LINEAR-filtered binds of that texture sample it trilinearly.
 * [MP6] Bits 1-7 of the u8 are a soften radius in destination texels: when
 * nonzero, level 0 is blurred (separable Gaussian, taps spanning about that
 * many texels each way) before the chain is rebuilt. See GXSetTexCopyFilter.
 */
#define GX_AURORA_SET_COPY_MIP_GEN 0x003B

/**
 * Drops cached offscreen color/depth targets once queued users have taken
 * their own references. Followed by nothing.
 */
#define GX_AURORA_DESTROY_FRAMEBUFFER_CACHE 0x003C

/**
 * Replay-only EFB copy barrier: preserves GXCopyTex(clear=true)'s attachment
 * clear without resolving into or mutating a CPU-addressed copy texture.
 * Followed by a u8 boolean.
 */
#define GX_AURORA_REPLAY_COPY_CLEAR 0x003D

/**
 * Draw primitives with the vertex count derived from a byte length, as written by
 * GXBegin(prim, fmt, GX_AUTO). Must be followed by a u8 draw opcode (vtxfmt|prim),
 * a u32 vertex data byte length, then that many bytes of vertex data. The byte length
 * must be a whole multiple of the current vertex size or zero (no draw).
 */
#define GX_AURORA_DRAW_SIZED 0x0040

/**
 * Draw pre-merged triangles with a prebuilt index buffer, as written by the display
 * list optimizer (aurora::gx::dl::optimize). Must be followed by a u8 draw opcode
 * (vtxfmt | GX_TRIANGLES), a u16 vertex count, a u32 index count, that many u16
 * indices, then vertex count * vertex size bytes of packed vertex data. Index data
 * is always host-endian regardless of stream endianness.
 */
#define GX_AURORA_DRAW_INDEXED 0x0041

#define GX2_SET_POLYGON_OFFSET 0x1000
#define GX2_SET_COVERAGE_BLEND_ALPHA 0x1001
#define GX2_SET_FOREGROUND_CAPTURE 0x1002
#define GX2_REPLAY_FOREGROUND_CAPTURE 0x1003
#define GX2_MARK_FOREGROUND_CAPTURE 0x1004
#define GX2_CERTIFY_POSITION_BOUNDS 0x1006
// [MP6] u16 material-output bits for the draws that follow (GX2SetMaterialOutput).
#define GX2_SET_MATERIAL_OUTPUT 0x1007
// [MP6] f32 x, f32 y: inside an offscreen pass, set the render viewport and
// scissor to the EFB placement of the logical ones, moved by (x, y) pixels
// (GX2SetEfbCoverageViewport). Resolved when decoded, from the viewport the
// stream has set by then.
#define GX2_SET_EFB_COVERAGE_VIEWPORT 0x1008
// [MP6] Draw resident geometry (GX2ResidentCreate) with the current state and
// vertex format GX_VTXFMT0 (as model display lists use):
// u32 handle, u32 vertex start (bytes into the geometry; the indices count
// vertices from it), u32 CPU byte offset and u32 vertex count of the vertices
// the indices use, u32 first index and u32 index count (triangles).
#define GX2_DRAW_RESIDENT 0x1009
// What a draw writes to the material target of an EFB pass that has one.
// The low two bits pick the mode. A draw that leaves them zero erases the
// target wherever it writes depth, so only the visible receiver keeps a value.
#define GX2_MATERIAL_ERASE 0u
#define GX2_MATERIAL_UNLIT 2u /* TEV result with channel lighting off, before fog */
#define GX2_MATERIAL_LIT 3u   /* the draw's own color before fog */
#define GX2_MATERIAL_TAG_254 (1u << 2)    /* alpha 254/255 instead of 1 */
#define GX2_MATERIAL_UNIT_STAGE0 (1u << 3) /* unlit: stage 0 color scale is 1 */
/* unlit: `count` (0-3) stages from `first` leave the color registers alone */
#define GX2_MATERIAL_SKIP_STAGES(first, count) ((((first) & 15u) << 4) | (((count) & 3u) << 8))

/* For a newly bound, immutable little-endian XYZ float position array whose
 * draw indices are already known to be in range. Bounds include every vertex.
 * Any array rebind or vertex-cache invalidation expires the certification. */
void GX2CertifyPositionBounds(const f32 minimum[3], const f32 maximum[3], u32 vertexCount);

/* [MP6] Resident geometry. vertexBytes are vertices in the layout of the GX
 * vertex format the draws will use (as a display list holds them); indices
 * are u32 triangle indices counted from a draw's vertex start. Uploaded once.
 * Returns 0 when the geometry cannot be made resident (draw it through GX).
 * GX2ResidentRelease retires a handle; draws of it in the next few ticks'
 * frames still work. GX2ResidentCollect runs once a tick. */
typedef struct {
  u32 attr;         /* GX_VA_POS, GX_VA_NRM, GX_VA_CLR0 or GX_VA_TEX0 */
  const void* data; /* the array GXSetArray binds; its bytes are uploaded */
  u32 size;
} GX2ResidentArray;
/* arrays: the geometry's static vertex arrays, uploaded with it. A draw uses
 * them in place of the bound arrays while the bound array is the same one
 * (same address, no larger) and no cache flush has touched it since. */
u32 GX2ResidentCreate(const void* vertexBytes, u32 vertexSize, const u32* indices, u32 indexCount,
                      const GX2ResidentArray* arrays, u32 arrayCount);
/* Optional 4x MSAA policy for the first draw of exactly drawIndices.
 * A nonempty [begin, end) separates those triangles in index order.
 * An empty interval requests a depth prepass for a solid cutout. */
u32 GX2ResidentCreateWithMsaa(const void* vertexBytes, u32 vertexSize, const u32* indices, u32 indexCount,
                              const GX2ResidentArray* arrays, u32 arrayCount, u16 drawIndices, u16 begin, u16 end);
/* Draws so far: from resident arrays, with staged arrays. */
void GX2ResidentStats(unsigned long long* fromResidentArrays, unsigned long long* withStagedArrays);
void GX2ResidentRelease(u32 handle);
void GX2ResidentCollect(void);
void GX2DrawResident(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex,
                     u32 indexCount);
#ifdef _WIN32
void GX2DrawResidentSamples(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex,
                            u32 indexCount);
void GX2DrawResidentRanges(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex,
                           u32 indexCount);
#endif

/* [MP6] Material records (lib/gx/material.hpp). Between GX2MaterialBegin and
 * GX2MaterialEnd the material registers a block sets (TEV, swap table, K
 * colours, colour registers, alpha compare, blend, z mode, stage counts and
 * cull, colour channels, texgens) are kept out of the stream; End writes
 * GX2_SET_MATERIAL with the handle of the record they make (u32 payload) and
 * returns it, or 0 when the block set none. Everything else the block writes
 * stays in the stream where it was written. */
#define GX2_SET_MATERIAL 0x100A
void GX2MaterialBegin(void);
u32 GX2MaterialEnd(void);
/* The record's BP z mode and blend mode: out = {zmode, zmask, cmode0, cmask}
 * (a register becomes (register & ~mask) | (value & mask)). 0 if unknown. */
int GX2MaterialDepthRegs(u32 handle, u32 out[4]);
/* Records made, blocks captured, entries in all records, writes captured,
 * blocks written to the stream because the registry was full. */
void GX2MaterialStats(unsigned long long out[5]);

/* [MP6] Diagnostic draw tag (u32 payload): the draws that follow carry it
 * until the next tag, and MP6_GPU_DRAW_TIMES prints it beside each draw's
 * GPU time. Draws with different tags are never merged. Written only while
 * MP6_GPU_DRAW_TIMES=1 (GX2DrawTagsEnabled), never into a display list. */
#define GX2_SET_DRAW_TAG 0x100B
int GX2DrawTagsEnabled(void);
void GX2SetDrawTag(u32 tag);

/* Native logical rectangle (x, y, width, height as u32). Follows the
 * hardware scissor pair when its biased coordinates would wrap. */
#define GX2_SET_LOGICAL_SCISSOR 0x100C
// [MP6] Same six words as GX2_DRAW_RESIDENT. At 4x MSAA, write the
// covered samples individually without changing the following draw.
#define GX2_DRAW_RESIDENT_SAMPLES 0x100D
// Same payload. Keep small groups of triangles in order at 4x MSAA.
#define GX2_DRAW_RESIDENT_RANGES 0x100E

/* One profile byte and GX2WaterFloatCount(profile) floats.
 * End restores the ordinary material program. */
#define GX2_BEGIN_WATER 0x100F
#define GX2_END_WATER 0x1010


/*
 * Debug marker stuff
 */

/**
 * Pushes a debug group to the backend graphics API. These may show in debugging tools such as RenderDoc.
 * It is considered an error to have unpopped debug groups at the end of the frame. They will be automatically cleared.
 */
void GXPushDebugGroup(const char* label);

/**
 * Pop a debug group previously pushed via GXPushDebugGroup().
 */
void GXPopDebugGroup();

/**
 * Sends a debug marker to the backend graphics API. These may show in debugging tools such as RenderDoc.
 */
void GXInsertDebugMarker(const char* label);

typedef enum _AuroraViewportPolicy {
  AURORA_VIEWPORT_FIT = 0,     // Preserve logical aspect in the content framebuffer
  AURORA_VIEWPORT_STRETCH = 1, // Match content framebuffer aspect to the native surface
  AURORA_VIEWPORT_NATIVE = 2,  // Use active framebuffer pixels directly
} AuroraViewportPolicy;

/**
 * Configures content framebuffer sizing and how GXSetViewport/GXSetScissor parameters are applied to rendering.
 * When AURORA_VIEWPORT_NATIVE is used, GXSetTexCopySrc/GXSetTexCopyDst will use native framebuffer resolution.
 */
void AuroraSetViewportPolicy(AuroraViewportPolicy policy);

/**
 * Retrieves the current content framebuffer size.
 */
void AuroraGetRenderSize(u32* width, u32* height);

/**
 * Sets the actual render viewport in native framebuffer coordinates.
 * Overrides the automatically scaled values set by the logical GXSetViewport.
 */
void GXSetViewportRender(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz);

/**
 * Sets the actual render scissor in native framebuffer coordinates.
 * Overrides the automatically scaled values set by the logical GXSetScissor.
 */
void GXSetScissorRender(u32 left, u32 top, u32 wd, u32 ht);

/* Map the last GX viewport and scissor to an EFB-sized private coverage
 * target. The offsets move the viewport in render pixels for MSAA sampling. */
void GX2SetEfbCoverageViewport(f32 offsetX, f32 offsetY);
// [MP6] The size in render pixels GX2SetEfbCoverageViewport gives a logical
// viewport of this size; 0 when there is none. Needs no decoded state.
int GX2EfbCoverageViewportSizeOf(f32 logicalWidth, f32 logicalHeight, f32 size[2]);

void GX2SetPolygonOffset(f32 mFrontOffset, f32 mFrontScale, f32 mBackOffset, f32 mBackScale, f32 mClamp);
/* In a private coverage pass, write source-over alpha independently of RGB. */
void GX2SetCoverageBlendAlpha(u32 enabled);
void GX2SetMaterialOutput(u32 bits);
/* Record prepared EFB draws for the current camera's private foreground pass.
 * Nonzero IDs are unique within a frame; zero ends a raw draw scope. */
void GX2SetForegroundCapture(u32 id);
#ifdef _WIN32
/* Close the scope and report whether the submitting thread emitted geometry. */
int GX2EndForegroundCapture(void);
#endif
void GX2MarkForegroundCapture(u32 id);
void GX2FinishForegroundCapture(u32 id);
void GX2ReplayForegroundCapture(u32 id);

/**
 * Load an arbitrary 4x4 projection matrix, avoiding the 6-parameter hardware encoding.
 */
void GXSetProjectionFull(const void* mtx);

/**
 * Create an offscreen framebuffer and switch rendering to it.
 * All subsequent GX rendering will target this framebuffer until GXRestoreFrameBuffer() is called.
 * Use GXCopyTex to resolve the offscreen content into a texture.
 */
void GXCreateFrameBuffer(u32 width, u32 height);

/**
 * Restore rendering to the main EFB framebuffer.
 * Must be called after GXCreateFrameBuffer() to resume normal rendering.
 */
void GXRestoreFrameBuffer(void);

/**
 * Opt subsequent GXCopyTex resolves in/out of renderer-generated mip chains
 * (see GX_AURORA_SET_COPY_MIP_GEN). Default off; copies made while off keep
 * their existing single-level behavior bit-for-bit.
 */
void GXSetTexCopyMipGen(u32 enable);

/**
 * [MP6] GXSetTexCopyMipGen plus a soften radius (destination texels, 0-127;
 * 0 = no blur) for subsequent resolves. Used for soft shadow-map edges.
 */
void GXSetTexCopyFilter(u32 mipGen, u32 softenTexels);

/**
 * FIFO-orders retirement of cached offscreen color/depth targets. Render
 * packets already queued keep their references alive until submission.
 */
void GXDestroyFrameBufferCache(void);

#if __cplusplus
}
#endif

#endif
