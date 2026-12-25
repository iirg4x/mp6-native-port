/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#include "number_button.hpp"
#include "../../audio/menu_sfx.hpp"

#include <algorithm>
#include <cstdint>
#include <fmt/format.h>

/* SAVESTATE CARVE-OUT: host-owned statics (RmlUi document
 * sources, UI framework state, debug-tool latches) must not be captured or
 * restored. Must sit AFTER this TU's own includes and at preprocessor TOP
 * LEVEL (build.py rejects a conditionally-nested include -- a platform
 * branch would silently uncarve the TU). See mp6_host_section.h. */
#include "mp6_host_section.h"


namespace mp6::ui {

SliderButton::SliderButton(Rml::Element *parent, Props props)
    : SelectButton(parent, props.key), mSliderProps(std::move(props))
{
    mRoot->SetAttribute("role", "slider");
    mRoot->SetAttribute("aria-valuemin", mSliderProps.min);
    mRoot->SetAttribute("aria-valuemax", mSliderProps.max);
}

void SliderButton::update()
{
    SelectButton::update();
    mRoot->SetAttribute("aria-valuenow", mSliderProps.getValue());
}

bool SliderButton::disabled() const { return mSliderProps.isDisabled && mSliderProps.isDisabled(); }
bool SliderButton::modified() const { return mSliderProps.isModified && mSliderProps.isModified(); }

Rml::String SliderButton::format_value() const
{
    return fmt::format("{}{}{}", mSliderProps.prefix, mSliderProps.getValue(), mSliderProps.suffix);
}

int SliderButton::adjacent(int direction) const
{
    const std::int64_t step = std::max(1, mSliderProps.step);
    const auto value = mSliderProps.getValue() + (direction < 0 ? -step : step);
    return int(std::clamp<std::int64_t>(value, mSliderProps.min, mSliderProps.max));
}

bool SliderButton::can_step(int direction) const
{
    return !disabled() && adjacent(direction) != mSliderProps.getValue();
}

bool SliderButton::reset()
{
    if (disabled() || !mSliderProps.defaultValue) return false;
    const int value = std::clamp(*mSliderProps.defaultValue, mSliderProps.min, mSliderProps.max);
    if (value == mSliderProps.getValue()) return false;
    mSliderProps.setValue(value);
    return true;
}

Rml::String SliderButton::step_label(int direction) const
{
    if (!can_step(direction)) return {};
    return fmt::format("{}{}{}", mSliderProps.prefix, adjacent(direction), mSliderProps.suffix);
}

bool SliderButton::handle_nav_command(NavCommand cmd)
{
    if (cmd != NavCommand::Left && cmd != NavCommand::Right) return cmd == NavCommand::Confirm;
    const int direction = cmd == NavCommand::Left ? -1 : 1;
    if (can_step(direction)) {
        mSliderProps.setValue(adjacent(direction));
        audio::play_menu_sound(audio::MenuSound::Move);
    }
    return true;
}

} // namespace mp6::ui
