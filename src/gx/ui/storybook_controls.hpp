#pragma once

#include "storybook_geometry.hpp"
#include "storybook_state.hpp"

namespace mp6::ui::storybook_controls {

// The painter and the hit test share book-space bounds. Only the row and page
// bands follow the paper curl. The tabs and prompt strip are flat.
struct Tabs {
    int count;
    float width() const { return count > 4 ? 218.f : 245.f; }
    float left(int index) const {
        const float start = (storybook_geometry::design_width - count * width() - (count - 1) * 16) / 2;
        return start + index * (width() + 16);
    }
};

enum class Action { None, Chapter, Choose, Reset, Back, Previous, Next, Focus, Activate, StepLeft, StepRight };
struct Hit {
    Action action = Action::None;
    int index = -1;
};

struct Prompt {
    float left, right;
    Action action;
};
inline constexpr Prompt choose{547, 725, Action::Choose}, reset{736, 890, Action::Reset},
    back{900, 1040, Action::Back}, previous{1049, 1125, Action::Previous}, next{1134, 1340, Action::Next};
inline constexpr Prompt prompts[] = {choose, reset, back, previous, next};

inline int adjacent_page_row(const StorybookState &book, int direction) {
    const int count = int(book.pages.size());
    int page = book.page_of(book.selected);
    // A page can consist entirely of unavailable options. Skip it without
    // crossing back onto the current page or ever focusing a disabled row.
    for (int n = 1; n < count; ++n) {
        page = (page + count + direction) % count;
        for (int i = book.page_begin(page); i < book.page_end(page); ++i)
            if (!book.rows[std::size_t(i)].disabled)
                return i;
    }
    return -1;
}

inline Hit hit_test(const StorybookState &book, float x, float y, float paperY, float footerLift, bool click) {
    if (click && y >= 0 && y < 105) {
        const Tabs tabs{int(book.chapters.size())};
        for (int i = 0; i < tabs.count; ++i)
            if (x >= tabs.left(i) && x <= tabs.left(i) + tabs.width())
                return {Action::Chapter, i};
    }
    if (click && y >= 877 - footerLift && y <= 941 - footerLift) {
        for (const auto &prompt : prompts)
            if (x >= prompt.left && x < prompt.right)
                return {prompt.action};
        return {};
    }
    if (x <= 140 || x >= 812)
        return {};
    if (click && x > 200 && x < 740 && paperY >= 625 && paperY < 680) {
        const int row = adjacent_page_row(book, x < 470 ? -1 : 1);
        return row < 0 ? Hit{} : Hit{Action::Focus, row};
    }
    const int page = book.page_of(book.selected);
    for (int i = book.page_begin(page); i < book.page_end(page); ++i) {
        const auto &row = book.rows[std::size_t(i)];
        if (row.disabled || paperY < row.top || paperY >= row.top + StorybookState::rowHeight)
            continue;
        if (!click)
            return {Action::Focus, i};
        if (row.adjustable && x > 540)
            return {x < 595 ? Action::StepLeft : Action::StepRight, i};
        return {Action::Activate, i};
    }
    return {};
}

} // namespace mp6::ui::storybook_controls
