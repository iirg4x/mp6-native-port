#pragma once

#include <cstdint>
#include <string_view>

#include <webgpu/webgpu_cpp.h>

namespace aurora::webgpu::gpu_prof {

#ifndef AURORA_PLAYER_BUILD
void initialize();
void shutdown();

void frame_begin(const wgpu::CommandEncoder& encoder);
void frame_end(const wgpu::CommandEncoder& encoder, uint64_t frameSeq = 0);
void after_submit();
const wgpu::PassTimestampWrites* pass_writes(std::string_view name);
bool capture_frame_active(); // render worker only

class Zone {
public:
  Zone(const wgpu::CommandEncoder& encoder, std::string_view name);
  ~Zone();
  Zone(const Zone&) = delete;
  Zone& operator=(const Zone&) = delete;

private:
  const wgpu::CommandEncoder* m_encoder = nullptr;
  uint32_t m_endQuery = 0;
};
#else
inline void initialize() {}
inline void shutdown() {}
inline void frame_begin(const wgpu::CommandEncoder&) {}
inline void frame_end(const wgpu::CommandEncoder&, uint64_t = 0) {}
inline void after_submit() {}
inline const wgpu::PassTimestampWrites* pass_writes(std::string_view) { return nullptr; }
inline bool capture_frame_active() { return false; }
struct Zone {
  Zone(const wgpu::CommandEncoder&, std::string_view) {}
};
#endif

} // namespace aurora::webgpu::gpu_prof
