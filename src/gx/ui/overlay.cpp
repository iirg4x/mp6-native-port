/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#include "overlay.hpp"

#include "lib/logging.hpp" /* [MP6] aurora internal, via -I AURORA_ROOT */
/* [MP6] dropped: #include "port/achievements.h" */
/* [MP6] dropped: #include "magic_enum.hpp" */
#include "window.hpp"
#include <aurora/aurora.h> /* aurora_presented_frames */
#include <aurora/gfx.h>    /* aurora_pipeline_warmup_poll: the shader build chip */

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_timer.h>
#include <algorithm>
#include <dolphin/pad.h>
#include "launcher_state.hpp" /* [MP6] replaces <port/settings.h> */
#ifdef __EMSCRIPTEN__
extern "C" int mp6_web_touch_device(void); /* src/android/touch_pad.cpp (EM_JS) */
#endif

/* Every stat panel is an overlay in this document, each with its own latch in
 * console_core.c, so panels stay visible while playing after the console
 * closes. The document is passive (never focused, pointer-events: none), so
 * only the bar takes input. build_stat_records() is shared with the console. */
#include "console.hpp"
#include "mp6_console.h"
#include "mp6_boot.h" /* mp6_tick_count -- the overlays' tick-based refresh limit */
#include "mp6_display.h" /* the badge names the OUTPUT'S refresh cap and the present mode */

/* SAVESTATE CARVE-OUT: host-owned statics (RmlUi document
 * sources, UI framework state, debug-tool latches) must not be captured or
 * restored. Must sit AFTER this TU's own includes and at preprocessor TOP
 * LEVEL (build.py rejects a conditionally-nested include -- a platform
 * branch would silently uncarve the TU). See mp6_host_section.h. */
extern "C" int mp6_ft_active(void);
#include "mp6_host_section.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace mp6::ui {
namespace {
    aurora::Module Log { "mp6::ui::overlay" };

    const Rml::String kDocumentSource = R"RML(
<rml>
<head>
    <link type="text/rcss" href="res/rml/overlay.rcss" />
)RML"
R"RML(
</head>
<body>
    <fps id="fps" />
)RML"
R"RML(
</body>
</rml>
)RML";

    constexpr auto kMenuNotificationDuration = std::chrono::milliseconds(2500);

    constexpr std::array<const char *, 4> kFpsCorners = { "tl", "tr", "bl", "br" };


    /* [MP6] replaces magic_enum::enum_name in the nav-command warn log. */
    const char *nav_command_name(NavCommand cmd)
    {
        switch (cmd) {
            case NavCommand::Up: return "Up";
            case NavCommand::Down: return "Down";
            case NavCommand::Left: return "Left";
            case NavCommand::Right: return "Right";
            case NavCommand::Next: return "Next";
            case NavCommand::Previous: return "Previous";
            case NavCommand::Confirm: return "Confirm";
            case NavCommand::Cancel: return "Cancel";
            case NavCommand::Menu: return "Menu";
            default: return "None";
        }
    }

    /* [MP6] rewrites the `"res/` href to our resolved res/ base. */
    Rml::String formatted_source(const Rml::String &raw)
    {
        char buf[4096];
        mp6::ui::format_document_source(raw.c_str(), buf, sizeof(buf));
        return Rml::String(buf);
    }

    Rml::Element *create_toast(Rml::Element *parent, const Toast &toast, Rml::Element *&progress_out)
    {
        progress_out = nullptr;
        auto *elem = append(parent, "toast");
        if (!toast.type.empty()) {
            elem->SetClass(toast.type, true);
        }
        {
            auto *heading = append(elem, "heading");
            if (toast.title.starts_with("<")) {
                heading->SetInnerRML(toast.title);
            }
            else {
                auto *span = append(heading, "span");
                span->SetInnerRML(toast.title);
            }
            if (toast.type == "achievement") {
                auto *icon = append(heading, "icon");
                icon->SetClass("trophy", true);
            }
            else if (toast.type == "controller") {
                auto *icon = append(heading, "icon");
                icon->SetClass("controller", true);
            }
        }
        {
            auto *message = append(elem, "message");
            if (toast.content.starts_with("<")) {
                message->SetInnerRML(toast.content);
            }
            else {
                auto *span = append(message, "span");
                span->SetInnerRML(toast.content);
            }
        }
        {
            progress_out = append(elem, "progress");
            progress_out->SetAttribute("value", 1.f);
        }
        return elem;
    }

    Rml::Element *create_controller_warning(Rml::Element *parent)
    {
        auto *elem = append(parent, "toast");
        elem->SetClass("controller-warning", true);

        auto *heading = append(elem, "heading");
        auto *title = append(heading, "span");
        title->SetInnerRML("No controller assigned");
        auto *icon = append(heading, "icon");
        icon->SetClass("warning", true);

        auto *message = append(elem, "message");
        auto *content = append(message, "span");
        content->SetInnerRML("Connect a USB or Bluetooth controller to play.");

        return elem;
    }

    SDL_Gamepad *gamepad_for_port(u32 port) noexcept
    {
        const s32 index = PADGetIndexForPort(port);
        if (index < 0) {
            return nullptr;
        }
        return PADGetSDLGamepadForIndex(static_cast<u32>(index));
    }

    Rml::String back_button_name()
    {
        if (auto *gamepad = gamepad_for_port(PAD_CHAN0)) {
            switch (SDL_GetGamepadType(gamepad)) {
                case SDL_GAMEPAD_TYPE_PS3:
                    return "Select";
                case SDL_GAMEPAD_TYPE_PS4:
                    return "Share";
                case SDL_GAMEPAD_TYPE_PS5:
                    return "Create";
                case SDL_GAMEPAD_TYPE_XBOX360:
                    return "Back";
                case SDL_GAMEPAD_TYPE_XBOXONE:
                    return "View";
                case SDL_GAMEPAD_TYPE_GAMECUBE:
                    return "R + Start";
                default:
                    break;
            }
        }
        return "Back";
    }

/* [MP6] desktop: Esc and F10 are the documented in-game menu hotkeys (F1 and the
 * R+Start chord also work -- the ripped partyboard bindings); Android: the
 * gear button on the touch overlay or a 3-finger tap. */
#if defined(__ANDROID__) || defined(TARGET_ANDROID) || (defined(__APPLE__) && TARGET_OS_IOS && !TARGET_OS_MACCATALYST)
    constexpr auto kMenuNotificationPrefix = "Gear button, 3-finger tap or";
#else
    constexpr auto kMenuNotificationPrefix = "Press Esc or";
#endif

    Rml::Element *create_menu_notification(Rml::Element *parent)
    {
        auto *elem = append(parent, "toast");
        elem->SetClass("menu-notification", true);

        auto *message = append(elem, "message");
        auto *row = append(message, "row");
        append(row, "span")->SetInnerRML(kMenuNotificationPrefix);
        auto *icon = append(row, "icon");
        icon->SetClass("controller", true);
        append(row, "span")->SetInnerRML(escape(back_button_name()));
        append(row, "span")->SetInnerRML("to open menu");

        return elem;
    }

    /* [MP6] A full-screen layer that centers the panel, so the panel lays
     * out as an ordinary flex child: it wraps inside its width cap on any
     * aspect ratio and stays clear of the corner badges. */
    Rml::Element *create_notice(Rml::Element *parent, const Notice &notice)
    {
        auto *layer = append(parent, "noticelayer");
        auto *elem = append(layer, "notice");
        if (!notice.type.empty()) {
            elem->SetClass(notice.type, true);
        }
        append(append(elem, "heading"), "span")->SetInnerRML(notice.title);
        append(append(elem, "message"), "span")->SetInnerRML(notice.content);
        return layer;
    }

    void remove_element(Rml::Element *&elem) noexcept
    {
        if (elem == nullptr) {
            return;
        }
        if (auto *parent = elem->GetParentNode()) {
            parent->RemoveChild(elem);
        }
        elem = nullptr;
    }

    void set_attribute_presence(Rml::Element *element, const char *name, bool present)
    {
        if (element == nullptr) {
            return;
        }
        if (present) {
            if (!element->HasAttribute(name)) {
                element->SetAttribute(name, "");
            }
        }
        else if (element->HasAttribute(name)) {
            element->RemoveAttribute(name);
        }
    }

    void set_pseudo_class(Rml::Element *element, const char *name, bool active)
    {
        if (element != nullptr && element->IsPseudoClassSet(name) != active) {
            element->SetPseudoClass(name, active);
        }
    }

    void open_transition(Rml::Element *element)
    {
        set_attribute_presence(element, "open", true);
        set_pseudo_class(element, "opened", true);
        set_pseudo_class(element, "done", false);
    }

    void close_transition(Rml::Element *element)
    {
        set_attribute_presence(element, "open", false);
    }

    void remove_toast(Rml::Element *&toast, Rml::Element *&progress) noexcept
    {
        /* The progress child is owned by the toast. Clear its borrowed pointer
         * before detaching the parent so no later frame can write through a
         * stale element. */
        progress = nullptr;
        remove_element(toast);
    }

} // namespace

Overlay::Overlay()
    : Document(formatted_source(kDocumentSource))
{
    mFpsCounter = mDocument->GetElementById("fps");

    listen(mDocument, Rml::EventId::Focus, [](Rml::Event &) { Log.warn("Overlay received focus"); });
    listen(mDocument, Rml::EventId::Transitionend, [this](Rml::Event &event) {
        if (mCurrentToast != nullptr && event.GetTargetElement() == mCurrentToast) {
            const auto &toasts = get_toasts();
            if (toasts.empty() || clock::now() >= mCurrentToastStartTime + toasts.front().duration) {
                set_pseudo_class(mCurrentToast, "done", true);
            }
        }
        else if (mControllerWarning != nullptr && event.GetTargetElement() == mControllerWarning && !mControllerWarning->HasAttribute("open")) {
            set_pseudo_class(mControllerWarning, "done", true);
        }
        else if (mMenuNotification != nullptr && event.GetTargetElement() == mMenuNotification && !mMenuNotification->HasAttribute("open")) {
            set_pseudo_class(mMenuNotification, "done", true);
        }
        else if (mNotice != nullptr && event.GetTargetElement() == mNotice && !mNotice->HasAttribute("open")) {
            set_pseudo_class(mNotice, "done", true);
        }
    });
}

#if defined(__ANDROID__) && defined(AURORA_PLAYER_BUILD)
Overlay::~Overlay()
{
    if (mFrameRate.active()) aurora_set_present_counting(false);
}
#endif

void Overlay::show()
{
    if (mDocument != nullptr) {
        mDocument->Show(Rml::ModalFlag::None, Rml::FocusFlag::None, Rml::ScrollFlag::None);
    }
}

void Overlay::update()
{
    Document::update();
    if (mDocument == nullptr) {
        return;
    }

    constexpr bool hudOn = false;

    if (mFpsCounter != nullptr) {
        if (cfg().showFps && !hudOn) { /* [MP6] our flat config in place of their ConfigVar registry */
#if defined(__ANDROID__) && defined(AURORA_PLAYER_BUILD)
            if (!mFrameRate.active()) aurora_set_present_counting(true);
#endif
            if (const auto reading = mFrameRate.update(SDL_GetTicksNS(), aurora_presented_frames)) {
                const double fps = *reading;
                const int idx = cfg().fpsCorner;
                const char *corner = kFpsCorners[idx];
#if defined(__ANDROID__)
                if (idx == 0) corner = "tl-gear";
#endif
                if (mFpsCounter->GetAttribute<Rml::String>("corner", "") != corner)
                    mFpsCounter->SetAttribute("corner", corner);
                set_attribute_presence(mFpsCounter, "open", true);
                const Rml::String text = fmt::format("{:.0f}", fps);
                if (mFpsCounter->GetInnerRML() != text) {
                    mFpsCounter->SetInnerRML(text);
                }
            }
        }
        else if (mFrameRate.active()) {
#if defined(__ANDROID__) && defined(AURORA_PLAYER_BUILD)
            aurora_set_present_counting(false);
#endif
            mFpsCounter->RemoveAttribute("open");
            mFrameRate.reset();
        }
    }

    u32 buttonCount;
    bool showControllerWarning = PADGetIndexForPort(PAD_CHAN0) < 0 && PADGetKeyButtonBindings(PAD_CHAN0, &buttonCount) == nullptr
        && dynamic_cast<Window *>(top_document()) == nullptr && dynamic_cast<WindowSmall *>(top_document()) == nullptr;
#ifndef __ANDROID__
    // The launcher runs before the first gameplay poll. The same keyboard
    // state used by mp6_pump_keyboard_to_pad already controls player one.
    if (showControllerWarning) {
        int keyCount = 0;
        if (SDL_GetKeyboardState(&keyCount) && keyCount > SDL_SCANCODE_RETURN) {
            showControllerWarning = false;
        }
    }
#endif
#ifdef __EMSCRIPTEN__
    // Phones and tablets: the on-screen controller is port 1's controller.
    if (mp6_web_touch_device()) {
        showControllerWarning = false;
    }
#elif defined(__ANDROID__)
    // The touch overlay is port 1's controller. It only marks the port
    // connected once the game polls input (aurora_bridge.c), which the
    // launcher shown before the first tick never does.
    if (mp6::ui::cfg().touch.enabled) {
        showControllerWarning = false;
    }
#endif
    if (showControllerWarning && mControllerWarning == nullptr) {
        mControllerWarning = create_controller_warning(mDocument);
    }
    else if (showControllerWarning && mControllerWarning != nullptr) {
        open_transition(mControllerWarning);
    }
    else if (!showControllerWarning && mControllerWarning != nullptr) {
        if (mControllerWarning->IsPseudoClassSet("done") || !mControllerWarning->IsPseudoClassSet("opened")) {
            remove_element(mControllerWarning);
        }
        else {
            close_transition(mControllerWarning);
        }
    }

    if (mMenuNotification != nullptr) {
        if (clock::now() >= mMenuNotificationStartTime + kMenuNotificationDuration) {
            if (mMenuNotification->IsPseudoClassSet("done") || !mMenuNotification->IsPseudoClassSet("opened")) {
                remove_element(mMenuNotification);
            }
            else {
                close_transition(mMenuNotification);
            }
        }
        else {
            open_transition(mMenuNotification);
        }
    }
    if (consume_menu_notification_request()) {
        if (mMenuNotification == nullptr) {
            mMenuNotification = create_menu_notification(mDocument);
        }
        mMenuNotificationStartTime = clock::now();
    }

    /* [MP6] The centered notice: a new generation replaces the panel at once;
     * an expired one fades out like the menu notification. */
    if (const Notice *notice = current_notice()) {
        if (mNotice != nullptr && mNoticeGeneration != notice_generation()) {
            remove_element(mNotice);
        }
        if (mNotice == nullptr) {
            mNotice = create_notice(mDocument, *notice);
            mNoticeGeneration = notice_generation();
        }
        open_transition(mNotice);
    }
    else if (mNotice != nullptr) {
        if (mNotice->IsPseudoClassSet("done") || !mNotice->IsPseudoClassSet("opened")) {
            remove_element(mNotice);
        }
        else {
            close_transition(mNotice);
        }
    }

    auto &toasts = get_toasts();
    if (mCurrentToast == nullptr) {
        if (!toasts.empty()) {
            const auto &toast = toasts.front();
            mCurrentToast = create_toast(mDocument, toast, mCurrentToastProgress);
            mCurrentToastStartTime = clock::now();
        }
    }
    else if (!toasts.empty()) {
        const auto &toast = toasts.front();
        const float duration = std::chrono::duration<float>(toast.duration).count();
        const float elapsed = std::chrono::duration<float>(clock::now() - mCurrentToastStartTime).count();
        const float ratio = duration > 0.0f ? std::clamp(elapsed / duration, 0.0f, 1.0f) : 1.0f;
        const auto remaining = 1.f - ratio;
        if (mCurrentToastProgress != nullptr && mCurrentToastProgress->GetAttribute<float>("value", -1.f) != remaining) {
            mCurrentToastProgress->SetAttribute("value", remaining);
        }
        if (remaining == 0.f) {
            if (mCurrentToast->IsPseudoClassSet("done") ||
                // Fallback for large gaps in time where we never actually opened it
                !mCurrentToast->IsPseudoClassSet("opened")) {
                remove_toast(mCurrentToast, mCurrentToastProgress);
                toasts.pop_front();
            }
            else {
                close_transition(mCurrentToast);
            }
        }
        else {
            open_transition(mCurrentToast);
        }
    }
}

bool Overlay::handle_nav_command(Rml::Event &event, NavCommand cmd)
{
    Log.warn("Overlay received nav command: {}", nav_command_name(cmd)); /* [MP6] no magic_enum */
    return false;
}

} // namespace mp6::ui
