// Submission state belongs to the GX producer. The decoder can run several
// frames behind it, so a hook cannot ask the worker what it has drawn.
#pragma once

namespace aurora::gx::fifo {

class ForegroundScope {
  enum class State { Idle, Empty, Submitted };
  State state = State::Idle;

public:
  void set_active(bool active) noexcept { state = active ? State::Empty : State::Idle; }
  void note_draw(bool hasGeometry, bool compilingList) noexcept {
    if (state == State::Empty && hasGeometry && !compilingList)
      state = State::Submitted;
  }
  bool submitted() const noexcept { return state == State::Submitted; }
};

#ifdef _WIN32
// GX has one producer, shared by immediate draws, lists and resident meshes.
inline ForegroundScope foregroundScope;
#endif

} // namespace aurora::gx::fifo
