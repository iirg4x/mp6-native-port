/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Credits: TwilitRealm

#include "pane.hpp"
#include "../../audio/menu_sfx.hpp"

#include "ui.hpp"
#include <RmlUi/Core/StringUtilities.h>
#include <algorithm>
#include <cassert>

/* SAVESTATE CARVE-OUT: host-owned statics (RmlUi document
 * sources, UI framework state, debug-tool latches) must not be captured or
 * restored. Must sit AFTER this TU's own includes and at preprocessor TOP
 * LEVEL (build.py rejects a conditionally-nested include -- a platform
 * branch would silently uncarve the TU). See mp6_host_section.h. */
#include "mp6_host_section.h"

namespace mp6::ui {

Pane::Pane(Rml::Element *parent) : FluentComponent(append(parent, "pane"))
{
    mRoot->SetClass("settings-list", true);
    listen(Rml::EventId::Keydown, [this](Rml::Event &event) {
        const auto cmd = map_nav_event(event);
        if (cmd == NavCommand::Up || cmd == NavCommand::Down) {
            if (move_focus(cmd == NavCommand::Down ? 1 : -1))
                event.StopPropagation();
        }
    });
}

SelectButton *Pane::focused_row() const
{
    return dynamic_cast<SelectButton *>(current());
}

bool Pane::move_focus(int direction)
{
    if (direction != -1 && direction != 1) return false;
    for (int i = mFocused + direction; i >= 0 && i < int(mChildren.size()); i += direction)
        if (mChildren[size_t(i)]->focus()) return true;
    return false;
}

bool Pane::focus()
{
    if (auto *item = current(); item && item->focus()) return true;
    for (const auto &child : mChildren)
        if (child->focus()) return true;
    return Component::focus();
}

void Pane::activate_focused()
{
    if (auto *item = current(); item && !item->disabled())
        item->root()->DispatchEvent(Rml::EventId::Click, {});
}

void Pane::refresh_details()
{
    mDetails = {};
    if (mDescribe) mDescribe(mDetails);
}

void Pane::select(int index, const Describe &describe)
{
    auto *item = control_at(size_t(index));
    if (!item || item->disabled() || index == mFocused) return;
    if (auto *previous = current()) {
        if (auto *choice = dynamic_cast<ControlledSelectButton *>(previous))
            choice->bind(nullptr);
        previous->root()->SetClass("current-row", false);
        audio::play_menu_sound(audio::MenuSound::Move);
    }
    mFocused = index;
    item->root()->SetClass("current-row", true);
    mDescribe = describe;
    refresh_details();
    if (auto *choice = dynamic_cast<ControlledSelectButton *>(item))
        choice->bind(&mDetails);
}

Component &Pane::register_control(Component &component, Describe describe)
{
    // Every entry is a child for the lifetime of this chapter. Capture the
    // stable index once so an idle display frame never walks the control list.
    const auto it = std::find_if(mChildren.begin(), mChildren.end(),
                                 [&](const auto &child) { return child.get() == &component; });
    assert(it != mChildren.end());
    const int index = int(it - mChildren.begin());
    auto *element = component.root();
    element->SetClass("setting-row", true);
    element->SetAttribute("data-group", mSectionTitle);
    if (auto *option = dynamic_cast<SelectButton *>(&component)) {
        element->SetAttribute("data-title", option->key_label());
    } else if (auto *button = dynamic_cast<Button *>(&component)) {
        element->SetAttribute("data-title", button->get_text());
    }
    // Give a hidden page its first enabled row's actual choices and help
    // before painting. Keyboard focus stays with the visible document.
    if (mFocused < 0 && !component.disabled())
        select(index, describe);
    component.listen(element, Rml::EventId::Focus,
                     [this, index, describe = std::move(describe)](Rml::Event &) { select(index, describe); });
    return component;
}

void SettingDetails::add_text(const std::string &text)
{
    if (!mDescription.empty()) return;
    // Print a concise first sentence without splitting a UTF-8 code point.
    auto brief = Rml::StringUtilities::StripWhitespace(text);
    const auto sentence = brief.find(". ");
    if (sentence != Rml::String::npos) brief.resize(sentence + 1);
    if (brief.size() > 200) {
        auto end = brief.rfind(' ', 197);
        if (end == Rml::String::npos) {
            end = 197;
            while (end && (static_cast<unsigned char>(brief[end]) & 0xc0) == 0x80) --end;
        }
        brief.resize(end);
        brief += "...";
    }
    mDescription = std::move(brief);
}

void SettingDetails::add_rml(const std::string &rml)
{
    if (!mDescription.empty()) return;
    std::string plain;
    bool tag = false;
    for (char c : rml) {
        if (c == '<') {
            plain += ' ';
            tag = true;
        } else if (c == '>') {
            tag = false;
        } else if (!tag) {
            plain += c;
        }
    }
    add_text(Rml::StringUtilities::DecodeRml(plain));
}

} // namespace mp6::ui
