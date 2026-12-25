#pragma once

#include "gx.hpp"

// [MP6] Motion vectors and projection jitter for the temporal upscalers
// (DLSS, XeSS, FSR). Recording thread only.
//
// While a temporal upscaler runs, every EFB draw also writes the screen-space
// motion of its pixels into a second color target. GX has no notion of an
// object, so a draw's previous-frame position matrices are found by pairing
// it with last frame's draws of the same geometry (position array, or the
// vertex bytes of an immediate-mode draw) and matrix slot, choosing the one
// whose translation is nearest (instances of one mesh share the geometry;
// depth sorting reorders them every frame). Draws that find no partner
// (freshly loaded meshes, changing text) report no motion of their own.
namespace aurora::gfx {
class UniformWriter;
}

namespace aurora::gx::motion {
// Bytes the motion block adds at the end of a draw's uniform: previous
// projection (64), jitter/viewport scale (16), previous position array start
// (16), previous position matrices.
constexpr u32 uniform_size(bool compactMatrices) noexcept {
  return 64 + 16 + 16 + sizeof(Mat3x4<float>) * (compactMatrices ? 1 : MaxPnMtx);
}

// Start of a recorded frame. active: this frame writes motion vectors.
void begin_frame(bool active) noexcept;
// A camera cut, scene change or resize: forget last frame's draws.
void reset() noexcept;

// The vertex bytes of the draw about to be recorded. Indexed draws are named
// by their position array; immediate-mode ones (sprites, text, board-space
// markers) by a hash of their vertices, which stay the same frame to frame
// in model space even while the matrix moves.
void note_draw_vertices(const u8* data, u32 size) noexcept;

// The position array of the draw about to be recorded, at range in this
// frame's storage. uploaded: range was just pushed (a new snapshot of the
// array; GX vertex-cache invalidations make several per frame). Skinned and
// morphed meshes rewrite their positions every frame under the same
// matrices, so matrix pairing alone reads them as still: when the bytes
// differ from last frame's matching snapshot, last frame's bytes are pushed
// too and the shader reads each vertex's previous position from them.
// `data` names the array, `source` is where its bytes are read.
// [MP6] A resident (static) position array: the previous positions are the
// same bytes at the same offset of the bound array buffer.
void note_resident_pos(u32 offset) noexcept;
void note_pos_array(const void* data, const void* source, u32 size, const gfx::Range& range,
                    bool uploaded) noexcept;

// Applies this frame's jitter to a draw projection (already viewport-clipped
// and depth-adjusted). plain receives the unjittered projection.
Mat4x4<float> jitter_projection(const Mat4x4<float>& proj, Mat4x4<float>& plain) noexcept;

// Appends the motion block for the current draw. plain is the unjittered
// projection returned by jitter_projection for this draw. full: write every
// position matrix (palette draws and the ubershader), else only the current.
void write_uniform(gfx::UniformWriter& buf, const Mat4x4<float>& plain, bool full) noexcept;

// [MP6] Retained replay with motion vectors (command_processor.cpp). A reused
// region must leave the pairing tables, and its draws' motion blocks, exactly
// as a decode of it would.
struct ReplayUpload {
  uintptr_t address; // the array's name
  const void* source; // where its bytes are read now
  u32 size;
  u32 offset;     // storage offset of the upload
  u32 prevOffset; // storage offset of last frame's bytes when pushed
  bool pushed;    // the recording pushed last frame's bytes
};
// Whether a decode now would push last frame's bytes for exactly the same uploads.
bool replay_uploads_match(const ReplayUpload* uploads, size_t count) noexcept;
// Advances the position snapshots as a decode would. Last frame's bytes of a
// pushed upload go to storage + (prevOffset - storageBase).
bool replay_uploads(const ReplayUpload* uploads, size_t count, u8* storage, u32 storageBase,
                    u32 storageSize) noexcept;
// Whether the last replay_uploads stood current positions in for previous
// ones: its bytes then differ from a decode's (an unused copy in storage)
// while every draw reads the same values.
bool replay_collapsed() noexcept;
// One draw's motion block, as write_uniform would build it now: pairs each
// matrix with last frame's and notes it for the next. pos holds the draw's
// current position matrices (count of them, from slot first). block (or null)
// receives the previous projection and previous matrices.
void replay_block(uintptr_t geometry, u32 first, u32 count, u32 current, const Mat3x4<float>* pos,
                  const Mat4x4<float>& plain, u8* block) noexcept;
// Retained verification runs a reuse and a decode from the same tables.
void save_state() noexcept;
void restore_state() noexcept;
// Offsets inside a motion block.
constexpr u32 BlockPrevProj = 0;
constexpr u32 BlockPrevPos = 64 + 16 + 16;
} // namespace aurora::gx::motion
