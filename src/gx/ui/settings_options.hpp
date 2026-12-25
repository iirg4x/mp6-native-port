#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace mp6::ui {

// Only the focused row builds its options. Every path (input, arrows, adjacent
// labels, reset) consults this list. No option owns an element or a document.
class SettingDetails {
public:
    struct Choice {
        std::string text;
        std::function<bool()> isSelected;
        bool isDefault = false;
        std::function<void()> apply;
    };

    void add_choice(Choice choice) { mChoices.push_back(std::move(choice)); }
    void add_text(const std::string &text);
    void add_rml(const std::string &text);
    const std::string &description() const { return mDescription; }

    bool can_step(int direction) const { return adjacent(direction) != nullptr; }

    bool step(int direction) const {
        const auto *choice = adjacent(direction);
        return choice && apply(*choice);
    }

    bool reset() const {
        for (const auto &choice : mChoices)
            if (choice.isDefault)
                return !selected(choice) && apply(choice);
        return false;
    }

    std::string step_label(int direction) const {
        const auto *choice = adjacent(direction, false);
        return choice ? choice->text : "";
    }

private:
    static bool selected(const Choice &choice) {
        return choice.isSelected && choice.isSelected();
    }

    static bool apply(const Choice &choice) {
        // A setting may rebuild the chapter during its own apply callback.
        const auto callback = choice.apply;
        if (!callback) return false;
        callback();
        return true;
    }

    const Choice *adjacent(int direction, bool allowCustom = true) const {
        if (mChoices.empty() || (direction != -1 && direction != 1)) return nullptr;
        for (std::size_t i = 0; i < mChoices.size(); ++i) {
            if (!selected(mChoices[i])) continue;
            if (direction < 0) return i ? &mChoices[i - 1] : nullptr;
            return i + 1 < mChoices.size() ? &mChoices[i + 1] : nullptr;
        }
        // A custom preset lies outside the enumerated list. Step in at
        // the corresponding end, but never wrap a value already on the list.
        if (!allowCustom) return nullptr;
        return direction < 0 ? &mChoices.back() : &mChoices.front();
    }

    std::vector<Choice> mChoices;
    std::string mDescription;
};

} // namespace mp6::ui
