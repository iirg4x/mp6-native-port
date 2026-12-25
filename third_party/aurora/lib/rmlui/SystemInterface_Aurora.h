#pragma once

#include <aurora/rmlui.hpp>
#include <RmlUi_Platform_SDL.h>

#include <atomic>

namespace aurora::rmlui {

class SystemInterface_Aurora : public SystemInterface_SDL {
public:
  SystemInterface_Aurora();
  ~SystemInterface_Aurora() override = default;
  bool LogMessage(Rml::Log::Type type, const Rml::String& message) override;
  void ActivateKeyboard(Rml::Vector2f caret_position, float line_height) override;
  void DeactivateKeyboard() override;

  // [MP6] The clock animations, transitions and smooth scrolling run on.
  // While a frame is recorded it is the time that frame will be shown
  // (SetFrameLead), so motion is even on the display however unevenly the
  // frames were built. It never runs backwards.
  double GetElapsedTime() override;

  // Custom API
  void SetInputType(InputType type) noexcept;
  void SetFrameLead(double seconds) noexcept { mFrameLead.store(seconds, std::memory_order_relaxed); }

private:
  InputType mTextInputType = InputType::Text;
  InputType mActiveTextInputType = InputType::Text;
  bool mHasActiveTextInputType = false;
  std::atomic<double> mFrameLead{0.0};
  std::atomic<double> mLastElapsed{0.0};
};

} // namespace aurora::rmlui
