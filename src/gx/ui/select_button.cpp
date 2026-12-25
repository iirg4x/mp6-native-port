/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#include "select_button.hpp"

#include "ui.hpp"

#include "settings_options.hpp"
#include "../../audio/menu_sfx.hpp"
#include <utility>

/* SAVESTATE CARVE-OUT: host-owned statics (RmlUi document
 * sources, UI framework state, debug-tool latches) must not be captured or
 * restored. Must sit AFTER this TU's own includes and at preprocessor TOP
 * LEVEL (build.py rejects a conditionally-nested include -- a platform
 * branch would silently uncarve the TU). See mp6_host_section.h. */
#include "mp6_host_section.h"

namespace mp6::ui {

SelectButton::SelectButton(Rml::Element *parent, Rml::String key)
    : FluentComponent(append(parent, "select-button")), mKey(std::move(key))
{
    mRoot->SetAttribute("aria-label", mKey);
    append(mRoot, "key")->SetInnerRML(escape(mKey));
    mValueElement = append(mRoot, "value");
    on_nav_command([this](Rml::Event &, NavCommand cmd) { return handle_nav_command(cmd); });
}

void SelectButton::step(int direction)
{
    if (!disabled() && (direction == -1 || direction == 1))
        handle_nav_command(direction < 0 ? NavCommand::Left : NavCommand::Right);
}

void SelectButton::update()
{
    set_disabled(disabled());
    const auto next = format_value();
    if (mValue != next) {
        mValue = next;
        mRoot->SetAttribute("aria-valuetext", mValue);
        mValueElement->SetInnerRML(escape(mValue));
    }
    mValueElement->SetClass("modified", modified());
    mRoot->SetAttribute("data-can-left", can_step(-1));
    mRoot->SetAttribute("data-can-right", can_step(1));
}

ControlledSelectButton::ControlledSelectButton(Rml::Element *parent, Props props)
    : SelectButton(parent, std::move(props.key)), mGetValue(std::move(props.getValue)),
      mIsDisabled(std::move(props.isDisabled)), mIsModified(std::move(props.isModified))
{
}

bool ControlledSelectButton::modified() const { return mIsModified && mIsModified(); }
bool ControlledSelectButton::disabled() const { return mIsDisabled && mIsDisabled(); }
Rml::String ControlledSelectButton::format_value() const { return mGetValue ? mGetValue() : ""; }

bool ControlledSelectButton::can_step(int direction) const
{
    if (disabled()) return false;
    return mCanStep ? mCanStep(direction) : mDetails && mDetails->can_step(direction);
}

Rml::String ControlledSelectButton::step_label(int direction) const
{
    return mDetails ? mDetails->step_label(direction) : "";
}

bool ControlledSelectButton::reset()
{
    if (!mDetails || disabled()) return false;
    return mReset ? mReset() : mDetails->reset();
}

bool ControlledSelectButton::handle_nav_command(NavCommand cmd)
{
    if (cmd != NavCommand::Left && cmd != NavCommand::Right && cmd != NavCommand::Confirm)
        return false;
    // A/Enter advances the same inline choice as Right. Reaching either end
    // consumes the command so navigation never falls through to the window.
    const int direction = cmd == NavCommand::Left ? -1 : 1;
    if (mDetails && can_step(direction) && mDetails->step(direction))
        audio::play_menu_sound(audio::MenuSound::Confirm);
    return true;
}

} // namespace mp6::ui
