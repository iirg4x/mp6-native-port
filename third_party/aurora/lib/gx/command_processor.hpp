#pragma once

#include "../internal.hpp"

#include <aurora/math.hpp>

namespace aurora::gx::fifo {

// Called at renderer lifecycle and direct test state resets.
void invalidate_pipeline_config() noexcept;

// Process a buffer of GX FIFO commands
void process(const uint8_t* data, uint32_t size, bool bigEndian);

// Already-processed FIFO only; use gfx::efb_depth_write_serial to drain first.
uint64_t efb_depth_write_serial() noexcept;
void expire_foreground_capture(uint64_t frame) noexcept;

// [MP6] Retained replay (compat/aurora/windows/0006): build_uniform reports
// every position/normal matrix it copies into a draw's uniforms while a replay
// stream is being recorded, so a later replay can patch just those bytes.
extern bool g_retainRecording;
void retained_note_matrix(size_t uniformOffset, uint32_t slot, bool normal) noexcept;
float water_phase(float seconds, size_t uniformOffset) noexcept;
void retained_note_texture_matrix(size_t uniformOffset, uint32_t slot) noexcept;
// [MP6] Motion vectors (motion.cpp): a draw's motion block at blockOffset,
// and each position-array upload, so a reuse can pair them again.
void retained_note_motion_block(size_t blockOffset, uintptr_t geometry, uint32_t first, uint32_t count,
                                uint32_t current, const Mat4x4<float>& plain) noexcept;
void retained_note_motion_upload(uintptr_t address, const void* source, uint32_t size, uint32_t offset,
                                 bool pushed, uint32_t prevOffset) noexcept;
// [MP6] Where build_uniform keeps a readable copy of the block it writes.
uint8_t* uniform_shadow(uint32_t capacity) noexcept;

} // namespace aurora::gx::fifo
