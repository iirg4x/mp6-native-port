/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#pragma once

#include "document.hpp"

#include <array>
#include <chrono>
#include "frame_rate.hpp"

#include "mp6_console.h" /* [MP6] MP6_CONSOLE_PANEL_COUNT -- the latch matrix below */

namespace mp6::ui {

class Overlay : public Document {
public:
    Overlay();
#if defined(__ANDROID__) && defined(AURORA_PLAYER_BUILD)
    ~Overlay() override;
#endif

    void show() override;
    void update() override;

protected:
    bool handle_nav_command(Rml::Event &event, NavCommand cmd) override;


    Rml::Element *mFpsCounter = nullptr;
    Rml::Element *mCurrentToast = nullptr;
    Rml::Element *mCurrentToastProgress = nullptr;
    Rml::Element *mControllerWarning = nullptr;
    Rml::Element *mMenuNotification = nullptr;
    Rml::Element *mNotice = nullptr; /* [MP6] the centered notice panel's layer */
    unsigned mNoticeGeneration = 0;
    clock::time_point mCurrentToastStartTime;
    clock::time_point mMenuNotificationStartTime;

    FrameRate mFrameRate;
};

} // namespace mp6::ui
