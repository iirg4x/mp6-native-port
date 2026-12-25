/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#pragma once

#include "component.hpp"
#include "ui.hpp"

#include <functional>
#include <utility>

namespace mp6::ui {

class SettingDetails;

// The control owns its live value and input semantics. Rml supplies focus and
// accessible labels. All visible text, arrows and toggles are drawn by the book.
class SelectButton : public FluentComponent<SelectButton> {
public:
    SelectButton(Rml::Element *parent, Rml::String key);
    void update() override;
    const Rml::String &key_label() const { return mKey; }
    const Rml::String &value_label() const { return mValue; }
    void step(int direction);

    virtual bool modified() const = 0;
    virtual bool can_step(int direction) const = 0;
    virtual bool reset() = 0;
    virtual Rml::String step_label(int direction) const = 0;

protected:
    virtual Rml::String format_value() const = 0;
    virtual bool handle_nav_command(NavCommand cmd) = 0;

private:
    Rml::String mKey, mValue;
    Rml::Element *mValueElement;
};

class ControlledSelectButton final : public SelectButton {
public:
    struct Props {
        Rml::String key;
        std::function<Rml::String()> getValue;
        std::function<bool()> isDisabled;
        std::function<bool()> isModified;
    };

    ControlledSelectButton(Rml::Element *parent, Props props);
    bool modified() const override;
    bool disabled() const override;
    bool can_step(int direction) const override;
    bool reset() override;
    Rml::String step_label(int direction) const override;

    // The pane lends its current options only to the focused control.
    void bind(const SettingDetails *details) { mDetails = details; }
    void step_availability(std::function<bool(int)> callback) { mCanStep = std::move(callback); }
    void on_reset(std::function<bool()> callback) { mReset = std::move(callback); }

protected:
    Rml::String format_value() const override;
    bool handle_nav_command(NavCommand cmd) override;

private:
    const SettingDetails *mDetails = nullptr;
    std::function<Rml::String()> mGetValue;
    std::function<bool()> mIsDisabled, mIsModified, mReset;
    std::function<bool(int)> mCanStep;
};

} // namespace mp6::ui
