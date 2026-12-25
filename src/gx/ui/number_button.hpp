/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#pragma once

#include "select_button.hpp"

#include <climits>
#include <optional>

namespace mp6::ui {

// Range control for player settings.
class SliderButton final : public SelectButton {
public:
    struct Props {
        Rml::String key;
        std::function<int()> getValue;
        std::function<void(int)> setValue;
        std::function<bool()> isDisabled;
        std::function<bool()> isModified;
        int min = 0;
        int max = INT_MAX;
        int step = 1;
        Rml::String prefix;
        Rml::String suffix;
        std::optional<int> defaultValue; // where Reset goes
    };
    SliderButton(Rml::Element *parent, Props props);
    void update() override;
    bool can_step(int direction) const override;
    bool disabled() const override;
    bool modified() const override;
    bool reset() override;
    Rml::String step_label(int direction) const override;
protected:
    Rml::String format_value() const override;
    bool handle_nav_command(NavCommand cmd) override;
private:
    int adjacent(int direction) const;
    Props mSliderProps;
};

} // namespace mp6::ui
