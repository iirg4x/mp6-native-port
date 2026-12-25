/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#pragma once

#include "button.hpp"
#include "component.hpp"
#include "select_button.hpp"
#include "settings_options.hpp"

namespace mp6::ui {

// One focusable list for the current chapter. The right-hand print is data,
// so arrows and descriptions never need a second tree of hidden controls.
class Pane : public FluentComponent<Pane> {
public:
    using Describe = std::function<void(SettingDetails &)>;

    explicit Pane(Rml::Element *parent);
    bool focus() override;
    bool move_focus(int direction);
    void activate_focused();
    int focused_index() const { return mFocused; }
    SelectButton *focused_row() const;
    size_t control_count() const { return mChildren.size(); }
    Component *control_at(size_t i) const { return i < mChildren.size() ? mChildren[i].get() : nullptr; }

    Component &register_control(Component &component, Describe describe);
    void refresh_details();
    const SettingDetails &details() const { return mDetails; }

    void add_section(const Rml::String &text) { mSectionTitle = text; }
    Button &add_button(Rml::String text)
    {
        return add_child<Button>(std::move(text));
    }
    ControlledSelectButton &add_select_button(ControlledSelectButton::Props props)
    {
        return add_child<ControlledSelectButton>(std::move(props));
    }

private:
    Component *current() const { return mFocused < 0 ? nullptr : control_at(size_t(mFocused)); }
    void select(int index, const Describe &describe);

    Rml::String mSectionTitle;
    int mFocused = -1;
    Describe mDescribe;
    SettingDetails mDetails;
};

} // namespace mp6::ui
