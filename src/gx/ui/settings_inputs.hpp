#pragma once

#include "launcher_state.hpp"
#include <cstring>
#include <tuple>

namespace mp6::ui {

// Values that can change outside the preferences file while the book is open.
struct SettingsRuntime {
    bool hdrSupported = false, rtShadowsSupported = false, rtAoSupported = false;
    bool profiler = false, recording = false, frameThread = false, freecam = false;
    bool operator==(const SettingsRuntime &) const = default;
};

struct SettingsChanges {
    bool rows;           // update controls and print a new spread
    bool pictureOptions; // rebuild the available hardware choices
};

class SettingsInputs {
public:
    SettingsChanges observe(const Mp6LauncherConfig &config, const SettingsRuntime &runtime) {
        const bool options = mValid && (runtime.rtShadowsSupported != mRuntime.rtShadowsSupported ||
                                       runtime.rtAoSupported != mRuntime.rtAoSupported);
        const bool rows = !mValid || runtime != mRuntime || !same_rows(config, mConfig);
        if (rows) {
            mConfig = config;
            mRuntime = runtime;
            mValid = true;
        }
        return {rows, options};
    }

private:
    // Compare each live preference in one place. Never compare padding, borrow
    // config storage across frames or poll launch-only environment overrides.
    static auto row_values(const Mp6LauncherConfig &c) {
        return std::tie(c.aa, c.ambientOcclusion, c.bloom, c.cameraEffects, c.hdr, c.fpsCorner,
                        c.heapScale, c.masterVolume, c.musicVolume, c.sfxVolume, c.menuMotion,
                        c.sfxVoices, c.shadowQuality, c.shadowSoft, c.rtShadows, c.rtGi, c.rtPbr,
                        c.rtAo, c.perPixelLighting, c.showFps, c.unlockedFps, c.smoothFrames,
                        c.anisotropy, c.textureUpscale, c.vsync, c.gpuBoost, c.bloomChain,
                        c.widescreen, c.windowMode, c.windowScale, c.tickHz, c.unlockAll,
                        c.quickPlay, c.microphone, c.touch.enabled, c.touch.size, c.touch.opacity,
                        c.touch.floating, c.touch.visible);
    }
    static bool same_rows(const Mp6LauncherConfig &a, const Mp6LauncherConfig &b) {
        return row_values(a) == row_values(b) &&
               std::strncmp(a.backend, b.backend, sizeof(a.backend)) == 0 &&
               std::strncmp(a.display, b.display, sizeof(a.display)) == 0;
    }

    bool mValid = false;
    Mp6LauncherConfig mConfig{};
    SettingsRuntime mRuntime{};
};

} // namespace mp6::ui
