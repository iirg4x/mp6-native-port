/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#pragma once
#include "select_button.hpp"

namespace mp6::ui {

class BoolButton final : public SelectButton {
public:
    struct Props {
        Rml::String key;
        std::function<bool()> getValue;
        std::function<void(bool)> setValue;
        std::function<bool()> isDisabled;
        std::function<bool()> isModified;
    };

    BoolButton(Rml::Element *parent, Props props);

    void update() override;
    bool modified() const override;
    bool disabled() const override;
    bool can_step(int direction) const override { return !disabled() && mGetValue() == (direction < 0); }
    bool reset() override;
    Rml::String step_label(int direction) const override;

protected:
    Rml::String format_value() const override;
    bool handle_nav_command(NavCommand cmd) override;

private:
    std::function<bool()> mGetValue;
    std::function<void(bool)> mSetValue;
    std::function<bool()> mIsDisabled;
    std::function<bool()> mIsModified;
};

} // namespace mp6::ui
