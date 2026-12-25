#pragma once

#include <cstdint>

namespace aurora::gfx {

#ifndef AURORA_PLAYER_BUILD
constexpr uint32_t DrawCountUnavailable = UINT32_MAX;
// One render worker (or the inline renderer) owns a frame's encoding. A
// prefix submit changes its encoder, and leaves this frame's counter intact.
inline constinit thread_local uint32_t encodedDraws = DrawCountUnavailable;

inline void note_encoded_draw() {
  if (encodedDraws != DrawCountUnavailable) ++encodedDraws;
}
#else
inline void note_encoded_draw() {}
#endif

template <typename Pass, typename... Args>
inline void draw(const Pass& pass, Args... args) {
  pass.Draw(args...);
  note_encoded_draw();
}

template <typename Pass, typename... Args>
inline void draw_indexed(const Pass& pass, Args... args) {
  pass.DrawIndexed(args...);
  note_encoded_draw();
}

} // namespace aurora::gfx
