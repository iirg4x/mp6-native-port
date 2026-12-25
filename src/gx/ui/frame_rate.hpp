#pragma once

#include <cstdint>
#include <optional>

namespace mp6::ui {

// Measure successful surface presents, including interpolated and held frames.
// Only read the renderer's existing count at the ends of a measurement window.
class FrameRate {
public:
    bool active() const { return mActive; }
    void reset() { mActive = false; }

    template <typename ReadPresents>
    std::optional<double> update(uint64_t nowNs, ReadPresents readPresents) {
        const auto elapsed = nowNs - mStartNs;
        if (mActive && elapsed < 500'000'000) return std::nullopt;
        const uint64_t presented = readPresents();
        const bool valid = mActive && elapsed < 2'000'000'000 && presented >= mStartCount;
        const uint64_t frames = presented - mStartCount;
        mStartNs = nowNs;
        mStartCount = presented;
        mActive = true;
        // Discard partial windows on enable, resume and renderer restart.
        if (!valid) return std::nullopt;
        return double(frames) * 1.0e9 / double(elapsed);
    }

private:
    uint64_t mStartNs = 0;
    uint64_t mStartCount = 0;
    bool mActive = false;
};

} // namespace mp6::ui
