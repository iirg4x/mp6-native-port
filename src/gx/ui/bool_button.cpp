/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#include "bool_button.hpp"
#include "../../audio/menu_sfx.hpp"

/* SAVESTATE CARVE-OUT: host-owned statics (RmlUi document
 * sources, UI framework state, debug-tool latches) must not be captured or
 * restored. Must sit AFTER this TU's own includes and at preprocessor TOP
 * LEVEL (build.py rejects a conditionally-nested include -- a platform
 * branch would silently uncarve the TU). See mp6_host_section.h. */
#include "mp6_host_section.h"


namespace mp6::ui {

BoolButton::BoolButton(Rml::Element *parent, Props props)
    : SelectButton(parent, std::move(props.key)), mGetValue(std::move(props.getValue)),
      mSetValue(std::move(props.setValue)), mIsDisabled(std::move(props.isDisabled)),
      mIsModified(std::move(props.isModified))
{
    mRoot->SetAttribute("role", "switch");
}

void BoolButton::update()
{
    SelectButton::update();
    mRoot->SetAttribute("aria-checked", mGetValue() ? "true" : "false");
}

bool BoolButton::modified() const { return mIsModified && mIsModified(); }
bool BoolButton::disabled() const { return mIsDisabled && mIsDisabled(); }
Rml::String BoolButton::format_value() const { return mGetValue() ? "On" : "Off"; }

bool BoolButton::reset()
{
    if (disabled() || !modified()) return false;
    mSetValue(!mGetValue());
    return true;
}

Rml::String BoolButton::step_label(int direction) const
{
    if (!can_step(direction)) return {};
    return direction < 0 ? "Off" : "On";
}

bool BoolButton::handle_nav_command(NavCommand cmd)
{
    if (cmd != NavCommand::Confirm && cmd != NavCommand::Left && cmd != NavCommand::Right)
        return false;
    const bool current = mGetValue();
    const bool next = cmd == NavCommand::Confirm ? !current : cmd == NavCommand::Right;
    if (next != current) {
        mSetValue(next);
        audio::play_menu_sound(audio::MenuSound::Confirm);
    }
    return true;
}

} // namespace mp6::ui
